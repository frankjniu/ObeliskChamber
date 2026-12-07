// Vertex shaders run as compute (for hosts that emulate geometry or transform feedback stages in compute): the vertex
// inputs and outputs the fixed-function pipeline would provide are replaced.
// - Vertex and instance ids: the vertex index comes from the local-memory slot the prologue fills from the index buffer (plus
//   the base vertex), the instance from the global invocation id; the bases come from the vertex info constant buffer.
// - Vertex attributes are fetched from per-attribute buffer textures at (attribute offset + vertex id * stride), with the
//   vertex id by vertex or by instance rate as the buffer is set up; packed RGB10A2 signed attributes are sign-extended
//   (and normalized) by hand, and components the format lacks read as (0, 0, 0, 1).
// - Outputs go to the invocation's local-memory vertex record, which the caller's code then writes out.
// GeometryToCompute does the same for geometry shaders; TryGetIoOffset below is shared.
//
// Derived from Ryujinx's Translation/Transforms/VertexToCompute (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results. Same results needs every inserted operation in the same order.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class VertexToCompute : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return usedFeatures.HasFlag(FeatureFlags.VtgAsCompute);
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            if (context.Definitions.Stage != ShaderStage.Vertex)
            {
                return node;
            }

            Operation operation = (Operation)node.Value;
            ResourceManager resources = context.ResourceManager;

            LinkedListNode<INode> newNode = node;

            if (operation.Inst == IrOp.Load && operation.StorageKind == StorageKind.Input)
            {
                newNode = ReplaceInputLoad(context, node, operation);
            }
            else if (operation.Inst == IrOp.Load && operation.StorageKind == StorageKind.Output)
            {
                if (VtgAsCompute.TryGetIoOffset(resources, operation, StorageKind.Output, out int outputOffset))
                {
                    newNode = node.List.AddBefore(node, new Operation(
                        IrOp.Load,
                        StorageKind.LocalMemory,
                        operation.Dest,
                        new[] { Const(resources.LocalVertexDataMemoryId), Const(outputOffset) }));
                }
                else
                {
                    context.GpuAccessor.Log($"Invalid output \"{(IoVariable)operation.GetSource(0).Value}\".");
                }
            }
            else if (operation.Inst == IrOp.Store && operation.StorageKind == StorageKind.Output)
            {
                if (VtgAsCompute.TryGetIoOffset(resources, operation, StorageKind.Output, out int outputOffset))
                {
                    Operand value = operation.GetSource(operation.SourcesCount - 1);

                    newNode = node.List.AddBefore(node, new Operation(
                        IrOp.Store,
                        StorageKind.LocalMemory,
                        (Operand)null,
                        new[] { Const(resources.LocalVertexDataMemoryId), Const(outputOffset), value }));
                }
                else
                {
                    context.GpuAccessor.Log($"Invalid output \"{(IoVariable)operation.GetSource(0).Value}\".");
                }
            }

            if (newNode != node)
            {
                IrUtil.DeleteNode(node, operation);
            }

            return newNode;
        }

        // Returns the node that now produces the input's value (node itself when the input stays as it is).
        private static LinkedListNode<INode> ReplaceInputLoad(TransformContext context, LinkedListNode<INode> node, Operation operation)
        {
            ResourceManager resources = context.ResourceManager;
            Operand dest = operation.Dest;
            IoVariable input = (IoVariable)operation.GetSource(0).Value;

            switch (input)
            {
                case IoVariable.BaseInstance:
                    return LoadVertexCount(resources, node, dest, BaseInstanceIndex);
                case IoVariable.BaseVertex:
                    return LoadVertexCount(resources, node, dest, BaseVertexIndex);
                case IoVariable.InstanceId:
                    return LoadInstanceId(node, dest);
                case IoVariable.InstanceIndex:
                    return LoadInstanceIndex(resources, node, dest);
                case IoVariable.VertexId:
                case IoVariable.VertexIndex:
                    return LoadVertexIndex(resources, node, dest);
                case IoVariable.UserDefined:
                    return FetchAttribute(context, node, operation.GetSource(1).Value, operation.GetSource(2).Value, dest);
                case IoVariable.GlobalId:
                case IoVariable.SubgroupEqMask:
                case IoVariable.SubgroupGeMask:
                case IoVariable.SubgroupGtMask:
                case IoVariable.SubgroupLaneId:
                case IoVariable.SubgroupLeMask:
                case IoVariable.SubgroupLtMask:
                    // Valid in a compute shader as they are.
                    return node;
                default:
                    context.GpuAccessor.Log($"Invalid input \"{input}\".");
                    return node;
            }
        }

        // One component of a vertex attribute, from the attribute's buffer texture.
        private static LinkedListNode<INode> FetchAttribute(TransformContext context, LinkedListNode<INode> node, int location, int component, Operand dest)
        {
            ResourceManager resources = context.ResourceManager;
            ShaderDefinitions definitions = context.Definitions;

            if (definitions.IsAttributePacked(location))
            {
                // A packed format: one texel holds every component; select the one wanted.
                bool needsSignExtend = definitions.IsAttributePackedRgb10A2Signed(location);

                SetBindingPair buffer = resources.Reservations.GetVertexBufferTextureSetAndBinding(location);
                Operand texel = needsSignExtend ? Local() : dest;
                Operand elementOffset = GenerateVertexOffset(resources, node, location, 0);

                LinkedListNode<INode> fetchNode = node.List.AddBefore(node, BufferFetch(buffer, 1 << component, texel, elementOffset));

                if (needsSignExtend)
                {
                    bool sint = definitions.IsAttributeSint(location);

                    // After the original load (which is deleted next): 10-bit RGB, 2-bit alpha.
                    SignExtend(node, component == 3 ? 2 : 10, !sint, dest, texel);
                }

                return fetchNode;
            }
            else
            {
                // One texel per component.
                SetBindingPair buffer = resources.Reservations.GetVertexBufferTextureSetAndBinding(location);
                Operand texel = component > 0 ? Local() : dest;
                Operand elementOffset = GenerateVertexOffset(resources, node, location, component);

                LinkedListNode<INode> fetchNode = node.List.AddBefore(node, BufferFetch(buffer, 1, texel, elementOffset));

                if (component > 0)
                {
                    fetchNode = SelectIfComponentExists(resources, fetchNode, location, component, dest, texel);
                }

                return fetchNode;
            }
        }

        private static TextureOperation BufferFetch(SetBindingPair buffer, int componentMask, Operand dest, Operand elementOffset)
        {
            return new TextureOperation(
                IrOp.TextureSample,
                SamplerType.TextureBuffer,
                TextureFormat.Unknown,
                TextureFlags.IntCoords,
                buffer.SetIndex,
                buffer.Binding,
                componentMask,
                [dest],
                [elementOffset]);
        }

        // Element index in the attribute's buffer: attribute offset + vertex id * stride (+ component), the vertex id taken
        // by vertex or by instance as the vertex info says for this attribute.
        private static Operand GenerateVertexOffset(ResourceManager resources, LinkedListNode<INode> node, int location, int component)
        {
            Operand vertexRateId = Local();
            LoadLocalMemory(node, vertexRateId, resources.LocalVertexIndexVertexRateMemoryId);

            Operand instanceRateId = Local();
            LoadLocalMemory(node, instanceRateId, resources.LocalVertexIndexInstanceRateMemoryId);

            Operand attributeOffset = Local();
            LoadVertexInfo(resources, node, attributeOffset, VertexInfoBufferField.VertexOffsets, location, 0);

            Operand isInstanceRate = Local();
            LoadVertexInfo(resources, node, isInstanceRate, VertexInfoBufferField.VertexOffsets, location, 1);

            Operand vertexId = Local();
            node.List.AddBefore(node, new Operation(IrOp.ConditionalSelect, vertexId, new[] { isInstanceRate, instanceRateId, vertexRateId }));

            Operand stride = Local();
            LoadVertexInfo(resources, node, stride, VertexInfoBufferField.VertexStrides, location, 0);

            Operand vertexBase = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, vertexBase, new[] { vertexId, stride }));

            Operand vertexOffset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, vertexOffset, new[] { attributeOffset, vertexBase }));

            if (component == 0)
            {
                return vertexOffset;
            }

            Operand elementOffset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, elementOffset, new[] { vertexOffset, Const(component) }));

            return elementOffset;
        }

        // dest = sign-extended low bits of src, scaled to [-1, 1] when normalize; inserted after node.
        private static LinkedListNode<INode> SignExtend(LinkedListNode<INode> node, int bits, bool normalize, Operand dest, Operand src)
        {
            Operand shiftedUp = Local();
            node = node.List.AddAfter(node, new Operation(IrOp.ShiftLeft, shiftedUp, new[] { src, Const(32 - bits) }));

            Operand extended = normalize ? Local() : dest;
            node = node.List.AddAfter(node, new Operation(IrOp.ShiftRightS32, extended, new[] { shiftedUp, Const(32 - bits) }));

            if (normalize)
            {
                Operand asFloat = Local();
                node = node.List.AddAfter(node, new Operation(IrOp.ConvertS32ToFP32, asFloat, new[] { extended }));
                node = node.List.AddAfter(node, new Operation(
                    IrOp.FP32 | IrOp.Multiply,
                    dest,
                    new[] { asFloat, ConstF(1f / (1 << (bits - 1))) }));
            }

            return node;
        }

        // dest = the component exists in the attribute's format ? src : (component 3 ? 1.0 : 0.0); inserted after node.
        // The vertex info's stride entry for the attribute has a flag per component.
        private static LinkedListNode<INode> SelectIfComponentExists(
            ResourceManager resources,
            LinkedListNode<INode> node,
            int location,
            int component,
            Operand dest,
            Operand src)
        {
            Operand componentExists = Local();
            node = node.List.AddAfter(node, VertexInfoLoad(resources, componentExists, VertexInfoBufferField.VertexStrides, location, component));

            return node.List.AddAfter(node, new Operation(
                IrOp.ConditionalSelect,
                dest,
                new[] { componentExists, src, ConstF(component == 3 ? 1f : 0f) }));
        }

        // Words of the vertex info's VertexCounts field.
        private const int BaseVertexIndex = 2;
        private const int BaseInstanceIndex = 3;

        private static LinkedListNode<INode> LoadVertexCount(ResourceManager resources, LinkedListNode<INode> node, Operand dest, int index)
        {
            return LoadVertexInfo(resources, node, dest, VertexInfoBufferField.VertexCounts, index);
        }

        // Vertex index = base vertex + vertex id (by vertex rate).
        private static LinkedListNode<INode> LoadVertexIndex(ResourceManager resources, LinkedListNode<INode> node, Operand dest)
        {
            Operand baseVertex = Local();
            Operand vertexId = Local();

            LoadVertexCount(resources, node, baseVertex, BaseVertexIndex);
            LoadLocalMemory(node, vertexId, resources.LocalVertexIndexVertexRateMemoryId);

            return node.List.AddBefore(node, new Operation(IrOp.Add, dest, new[] { baseVertex, vertexId }));
        }

        // Instance index = base instance + instance id.
        private static LinkedListNode<INode> LoadInstanceIndex(ResourceManager resources, LinkedListNode<INode> node, Operand dest)
        {
            Operand baseInstance = Local();
            Operand instanceId = Local();

            LoadVertexCount(resources, node, baseInstance, BaseInstanceIndex);
            LoadInstanceId(node, instanceId);

            return node.List.AddBefore(node, new Operation(IrOp.Add, dest, new[] { baseInstance, instanceId }));
        }

        // The instance id is the global invocation id's y.
        private static LinkedListNode<INode> LoadInstanceId(LinkedListNode<INode> node, Operand dest)
        {
            Operand[] sources = [Const((int)IoVariable.GlobalId), Const(1)];

            return node.List.AddBefore(node, new Operation(IrOp.Load, StorageKind.Input, dest, sources));
        }

        private static LinkedListNode<INode> LoadLocalMemory(LinkedListNode<INode> node, Operand dest, int memoryId)
        {
            Operand[] sources = [Const(memoryId)];

            return node.List.AddBefore(node, new Operation(IrOp.Load, StorageKind.LocalMemory, dest, sources));
        }

        private static LinkedListNode<INode> LoadVertexInfo(
            ResourceManager resources,
            LinkedListNode<INode> node,
            Operand dest,
            VertexInfoBufferField field,
            params int[] indices)
        {
            return node.List.AddBefore(node, VertexInfoLoad(resources, dest, field, indices));
        }

        private static Operation VertexInfoLoad(ResourceManager resources, Operand dest, VertexInfoBufferField field, params int[] indices)
        {
            Operand[] sources = new Operand[2 + indices.Length];

            sources[0] = Const(resources.Reservations.VertexInfoConstantBufferBinding);
            sources[1] = Const((int)field);

            for (int i = 0; i < indices.Length; i++)
            {
                sources[2 + i] = Const(indices[i]);
            }

            return new Operation(IrOp.Load, StorageKind.ConstantBuffer, dest, sources);
        }
    }

    static class VtgAsCompute
    {
        // Where an input or output (by variable, location and component) sits in the per-vertex records the compute
        // emulation keeps (ResourceReservations). Sources: variable, [location for user attributes], ..., component last
        // (before the value for a store).
        public static bool TryGetIoOffset(ResourceManager resources, Operation operation, StorageKind storageKind, out int offset)
        {
            bool isStore = operation.Inst == IrOp.Store;
            int componentIndex = operation.SourcesCount - (isStore ? 2 : 1);

            IoVariable ioVariable = (IoVariable)operation.GetSource(0).Value;

            if (ioVariable == IoVariable.UserDefined)
            {
                int location = operation.GetSource(1).Value;
                int component = operation.GetSource(componentIndex).Value;

                return resources.Reservations.TryGetOffset(storageKind, location, component, out offset);
            }

            if (ResourceReservations.IsVectorOrArrayVariable(ioVariable))
            {
                int component = operation.GetSource(componentIndex).Value;

                return resources.Reservations.TryGetOffset(storageKind, ioVariable, component, out offset);
            }

            return resources.Reservations.TryGetOffset(storageKind, ioVariable, out offset);
        }
    }
}
