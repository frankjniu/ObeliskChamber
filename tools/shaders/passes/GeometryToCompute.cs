// Geometry shaders run as compute (for hosts that emulate the geometry stage in compute): one invocation per input primitive
// and geometry-shader invocation (global id x = primitive index (vertices start at x * input vertex count), y = instance, z = invocation).
// - Per-vertex inputs are read from the vertex stage's output buffer, at the vertex the topology remap table gives for the
//   primitive's vertex index.
// - Outputs are kept in the invocation's local-memory vertex record; EmitVertex copies the record to the next slot of the
//   invocation's region of the output vertex buffer and appends its index to the output index buffer; EndPrimitive appends
//   a primitive restart (-1).
// - The invocation and primitive ids come from the global invocation id.
//
// Derived from Ryujinx's Translation/Transforms/GeometryToCompute (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results. Same results needs every inserted operation in the same order.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class GeometryToCompute : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return usedFeatures.HasFlag(FeatureFlags.VtgAsCompute);
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            if (context.Definitions.Stage != ShaderStage.Geometry)
            {
                return node;
            }

            Operation operation = (Operation)node.Value;
            ResourceManager resources = context.ResourceManager;

            LinkedListNode<INode> newNode = node;

            switch (operation.Inst)
            {
                case IrOp.EmitVertex:
                    newNode = EmitVertex(context.Definitions, resources, node);
                    break;
                case IrOp.EndPrimitive:
                    newNode = EndPrimitive(context.Definitions, resources, node);
                    break;
                case IrOp.Load when operation.StorageKind == StorageKind.Input:
                    newNode = ReplaceInputLoad(context, node, operation);
                    break;
                case IrOp.Load when operation.StorageKind == StorageKind.Output:
                    if (VtgAsCompute.TryGetIoOffset(resources, operation, StorageKind.Output, out int loadOffset))
                    {
                        newNode = node.List.AddBefore(node, new Operation(
                            IrOp.Load,
                            StorageKind.LocalMemory,
                            operation.Dest,
                            new[] { Const(resources.LocalVertexDataMemoryId), Const(loadOffset) }));
                    }
                    else
                    {
                        context.GpuAccessor.Log($"Invalid output \"{(IoVariable)operation.GetSource(0).Value}\".");
                    }

                    break;
                case IrOp.Store when operation.StorageKind == StorageKind.Output:
                    if (VtgAsCompute.TryGetIoOffset(resources, operation, StorageKind.Output, out int storeOffset))
                    {
                        Operand value = operation.GetSource(operation.SourcesCount - 1);

                        newNode = node.List.AddBefore(node, new Operation(
                            IrOp.Store,
                            StorageKind.LocalMemory,
                            (Operand)null,
                            new[] { Const(resources.LocalVertexDataMemoryId), Const(storeOffset), value }));
                    }
                    else
                    {
                        context.GpuAccessor.Log($"Invalid output \"{(IoVariable)operation.GetSource(0).Value}\".");
                    }

                    break;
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
            IoVariable input = (IoVariable)operation.GetSource(0).Value;

            if (VtgAsCompute.TryGetIoOffset(resources, operation, StorageKind.Input, out int inputOffset))
            {
                // Sources: variable, [location], primitive vertex, ...
                Operand primVertex = input == IoVariable.UserDefined ? operation.GetSource(2) : operation.GetSource(1);

                Operand elementOffset = InputElementOffset(resources, node, inputOffset, primVertex);

                return node.List.AddBefore(node, new Operation(
                    IrOp.Load,
                    StorageKind.StorageBuffer,
                    operation.Dest,
                    new[] { Const(resources.Reservations.VertexOutputStorageBufferBinding), Const(0), elementOffset }));
            }

            switch (input)
            {
                case IoVariable.InvocationId:
                    return LoadInvocationId(node, operation.Dest);
                case IoVariable.PrimitiveId:
                    return LoadPrimitiveId(resources, node, operation.Dest);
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

        private static LinkedListNode<INode> EmitVertex(ShaderDefinitions definitions, ResourceManager resources, LinkedListNode<INode> node)
        {
            int vertexBufferBinding = resources.Reservations.GeometryVertexOutputStorageBufferBinding;
            int indexBufferBinding = resources.Reservations.GeometryIndexOutputStorageBufferBinding;
            int stride = resources.Reservations.OutputSizePerInvocation;

            // The vertex's slot: this invocation's region of the vertex buffer + vertices emitted so far.
            Operand vertexCount = IncrementLocalMemory(node, resources.LocalGeometryOutputVertexCountMemoryId);
            Operand vertexRegion = InvocationRegionOffset(
                resources,
                node,
                definitions.MaxOutputVertices * definitions.ThreadsPerInputPrimitive,
                definitions.ThreadsPerInputPrimitive);
            Operand vertexSlot = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, vertexSlot, new[] { vertexRegion, vertexCount }));

            Operand indexSlot = NextIndexSlot(definitions, resources, node);

            node.List.AddBefore(node, new Operation(
                IrOp.Store,
                StorageKind.StorageBuffer,
                null,
                new[] { Const(indexBufferBinding), Const(0), indexSlot, vertexSlot }));

            // Copy the vertex record, word by word.
            Operand recordOffset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, recordOffset, new[] { vertexSlot, Const(stride) }));

            // Stays the EmitVertex itself (which is then kept) when the record is empty.
            LinkedListNode<INode> lastNode = node;

            for (int word = 0; word < stride; word++)
            {
                Operand wordOffset;

                if (word > 0)
                {
                    wordOffset = Local();
                    node.List.AddBefore(node, new Operation(IrOp.Add, wordOffset, new[] { recordOffset, Const(word) }));
                }
                else
                {
                    wordOffset = recordOffset;
                }

                Operand value = Local();
                node.List.AddBefore(node, new Operation(
                    IrOp.Load,
                    StorageKind.LocalMemory,
                    value,
                    new[] { Const(resources.LocalVertexDataMemoryId), Const(word) }));

                lastNode = node.List.AddBefore(node, new Operation(
                    IrOp.Store,
                    StorageKind.StorageBuffer,
                    null,
                    new[] { Const(vertexBufferBinding), Const(0), wordOffset, value }));
            }

            return lastNode;
        }

        private static LinkedListNode<INode> EndPrimitive(ShaderDefinitions definitions, ResourceManager resources, LinkedListNode<INode> node)
        {
            int indexBufferBinding = resources.Reservations.GeometryIndexOutputStorageBufferBinding;

            Operand indexSlot = NextIndexSlot(definitions, resources, node);

            // Primitive restart.
            return node.List.AddBefore(node, new Operation(
                IrOp.Store,
                StorageKind.StorageBuffer,
                null,
                new[] { Const(indexBufferBinding), Const(0), indexSlot, Const(-1) }));
        }

        // The next slot of this invocation's region of the index buffer (counting it).
        private static Operand NextIndexSlot(ShaderDefinitions definitions, ResourceManager resources, LinkedListNode<INode> node)
        {
            Operand indexCount = IncrementLocalMemory(node, resources.LocalGeometryOutputIndexCountMemoryId);
            Operand indexRegion = InvocationRegionOffset(
                resources,
                node,
                definitions.GetGeometryOutputIndexBufferStride(),
                definitions.ThreadsPerInputPrimitive);
            Operand indexSlot = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, indexSlot, new[] { indexRegion, indexCount }));

            return indexSlot;
        }

        // primitive id * stride + invocation id * (stride / invocations per primitive).
        private static Operand InvocationRegionOffset(ResourceManager resources, LinkedListNode<INode> node, int stride, int threadsPerInputPrimitive)
        {
            Operand primitiveId = Local();
            LoadPrimitiveId(resources, node, primitiveId);

            Operand primitiveOffset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, primitiveOffset, new[] { primitiveId, Const(stride) }));

            Operand invocationId = Local();
            LoadInvocationId(node, invocationId);

            Operand invocationOffset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, invocationOffset, new[] { invocationId, Const(stride / threadsPerInputPrimitive) }));

            Operand offset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, offset, new[] { primitiveOffset, invocationOffset }));

            return offset;
        }

        // Loads the counter, stores counter + 1; returns the old value.
        private static Operand IncrementLocalMemory(LinkedListNode<INode> node, int memoryId)
        {
            Operand oldValue = Local();
            node.List.AddBefore(node, new Operation(IrOp.Load, StorageKind.LocalMemory, oldValue, new[] { Const(memoryId) }));

            Operand newValue = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, newValue, new[] { oldValue, Const(1) }));

            node.List.AddBefore(node, new Operation(IrOp.Store, StorageKind.LocalMemory, null, new[] { Const(memoryId), newValue }));

            return oldValue;
        }

        // Word offset of an input in the vertex stage's output buffer: (instance * vertex count + remapped vertex) * input
        // record size + the input's offset in the record.
        private static Operand InputElementOffset(ResourceManager resources, LinkedListNode<INode> node, int elementOffset, Operand primVertex)
        {
            Operand vertexCount = Local();
            LoadVertexCount(resources, node, vertexCount);

            Operand inputVertex = Local();
            node.List.AddBefore(node, new Operation(
                IrOp.Load,
                StorageKind.LocalMemory,
                inputVertex,
                new[] { Const(resources.LocalTopologyRemapMemoryId), primVertex }));

            Operand instanceIndex = Local();
            LoadGlobalId(node, instanceIndex, 1);

            Operand instanceBase = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, instanceBase, new[] { instanceIndex, vertexCount }));

            Operand vertexIndex = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, vertexIndex, new[] { instanceBase, inputVertex }));

            Operand recordOffset = Local();
            node.List.AddBefore(node, new Operation(
                IrOp.Multiply,
                recordOffset,
                new[] { vertexIndex, Const(resources.Reservations.InputSizePerInvocation) }));

            if (elementOffset == 0)
            {
                return recordOffset;
            }

            Operand offset = Local();
            node.List.AddBefore(node, new Operation(IrOp.Add, offset, new[] { recordOffset, Const(elementOffset) }));

            return offset;
        }

        // Primitive id = instance * vertex count + global id x.
        private static LinkedListNode<INode> LoadPrimitiveId(ResourceManager resources, LinkedListNode<INode> node, Operand dest)
        {
            Operand vertexCount = Local();
            LoadVertexCount(resources, node, vertexCount);

            Operand vertexIndex = Local();
            LoadGlobalId(node, vertexIndex, 0);

            Operand instanceIndex = Local();
            LoadGlobalId(node, instanceIndex, 1);

            Operand instanceBase = Local();
            node.List.AddBefore(node, new Operation(IrOp.Multiply, instanceBase, new[] { instanceIndex, vertexCount }));

            return node.List.AddBefore(node, new Operation(IrOp.Add, dest, new[] { instanceBase, vertexIndex }));
        }

        private static LinkedListNode<INode> LoadInvocationId(LinkedListNode<INode> node, Operand dest)
        {
            return LoadGlobalId(node, dest, 2);
        }

        private static LinkedListNode<INode> LoadGlobalId(LinkedListNode<INode> node, Operand dest, int axis)
        {
            return node.List.AddBefore(node, new Operation(
                IrOp.Load,
                StorageKind.Input,
                dest,
                new[] { Const((int)IoVariable.GlobalId), Const(axis) }));
        }

        // Word 0 of the vertex info's VertexCounts field: vertices per instance.
        private static void LoadVertexCount(ResourceManager resources, LinkedListNode<INode> node, Operand dest)
        {
            node.List.AddBefore(node, new Operation(
                IrOp.Load,
                StorageKind.ConstantBuffer,
                dest,
                new[] { Const(resources.Reservations.VertexInfoConstantBufferBinding), Const((int)VertexInfoBufferField.VertexCounts), Const(0) }));
        }
    }
}
