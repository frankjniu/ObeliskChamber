// Shaders the translator writes itself, from what a program's context knows: the vertex shader that feeds the host
// rasterizer from the output buffer of a vertex or geometry stage run as compute (it reads its vertex's words back into
// the outputs, transform feedback included), and a passthrough geometry shader that copies each input vertex to the
// output (for hosts without the layer output in vertex shaders: it writes the layer from the given attribute).
//
// Derived from Ryujinx's Translation/TranslatorContext (GenerateVertexPassthroughForCompute, GenerateGeometryPassthrough;
// MIT, Copyright (c) Ryujinx Team and Contributors) with the same results: the same operations in the same order, over
// the output layout in its insertion order.

using Nx.Shaders.Passes;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System.Numerics;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using static Ryujinx.Graphics.Shader.Translation.Translator;

namespace Ryujinx.Graphics.Shader.Translation
{
    public partial class TranslatorContext
    {
        /// <summary>
        /// The vertex shader drawn after vertex/geometry as compute: vertex v (instance i: v + i * vertex count, for a
        /// vertex stage) reads its words at v * stride from the output buffer into the outputs.
        /// </summary>
        public ShaderProgram GenerateVertexPassthroughForCompute()
        {
            AttributeUsage attributeUsage = new(GpuAccessor);
            ResourceManager resourceManager = new(ShaderStage.Vertex, GpuAccessor);

            ResourceReservations reservations = GetResourceReservations();

            int vertexInfoCbBinding = reservations.VertexInfoConstantBufferBinding;

            if (Stage == ShaderStage.Vertex)
            {
                resourceManager.Properties.AddOrUpdateConstantBuffer(new(BufferLayout.Std140, 0, vertexInfoCbBinding, "vb_info", VertexInfoBuffer.GetStructureType()));
            }

            StructureType vertexInputStruct = new(new StructureField[] { new(AggregateType.Array | AggregateType.FP32, "data", 0) });

            int vertexDataSbBinding = reservations.VertexOutputStorageBufferBinding;
            resourceManager.Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, 1, vertexDataSbBinding, "vb_input", vertexInputStruct));

            EmitterContext context = new();

            Operand vertexIndex = Options.TargetApi == TargetApi.OpenGL
                ? context.Load(StorageKind.Input, IoVariable.VertexId)
                : context.Load(StorageKind.Input, IoVariable.VertexIndex);

            if (Stage == ShaderStage.Vertex)
            {
                Operand vertexCount = context.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(0));

                // The base instance is always zero when this shader is used, so either instance built-in will do.
                Operand instanceId = Options.TargetApi == TargetApi.OpenGL
                    ? context.Load(StorageKind.Input, IoVariable.InstanceId)
                    : context.Load(StorageKind.Input, IoVariable.InstanceIndex);

                vertexIndex = context.IAdd(context.IMultiply(instanceId, vertexCount), vertexIndex);
            }

            Operand baseOffset = context.IMultiply(vertexIndex, Const(reservations.OutputSizePerInvocation));

            foreach ((IoDefinition ioDefinition, int inputOffset) in reservations.Offsets)
            {
                if (ioDefinition.StorageKind != StorageKind.Output)
                {
                    continue;
                }

                Operand vertexOffset = inputOffset != 0 ? context.IAdd(baseOffset, Const(inputOffset)) : baseOffset;
                Operand value = context.Load(StorageKind.StorageBuffer, vertexDataSbBinding, Const(0), vertexOffset);

                if (ioDefinition.IoVariable == IoVariable.UserDefined)
                {
                    context.Store(StorageKind.Output, ioDefinition.IoVariable, null, Const(ioDefinition.Location), Const(ioDefinition.Component), value);
                    attributeUsage.SetOutputUserAttribute(ioDefinition.Location);
                }
                else if (ResourceReservations.IsVectorOrArrayVariable(ioDefinition.IoVariable))
                {
                    context.Store(StorageKind.Output, ioDefinition.IoVariable, null, Const(ioDefinition.Component), value);
                }
                else
                {
                    context.Store(StorageKind.Output, ioDefinition.IoVariable, null, value);
                }
            }

            Function function = MainFunction(context);

            TransformFeedbackOutput[] transformFeedbackOutputs = GetTransformFeedbackOutputs(GpuAccessor, out ulong transformFeedbackVecMap);

            ShaderDefinitions definitions = new(ShaderStage.Vertex, transformFeedbackVecMap, transformFeedbackOutputs)
            {
                LastInVertexPipeline = true,
            };

            return Generate(new[] { function }, attributeUsage, definitions, definitions, resourceManager, FeatureFlags.None, 0);
        }

        /// <summary>
        /// A geometry shader emitting the input primitive unchanged: per vertex, every user attribute this stage writes
        /// (and the layer attribute, if set, as the layer instead), then the position.
        /// </summary>
        public ShaderProgram GenerateGeometryPassthrough()
        {
            int outputAttributesMask = AttributeUsage.UsedOutputAttributes;
            int layerOutputAttr = LayerOutputAttribute;

            if (LayerOutputWritten)
            {
                outputAttributesMask |= 1 << ((layerOutputAttr - AttributeConsts.UserAttributeBase) / 16);
            }

            (OutputTopology outputTopology, int maxOutputVertices) = Definitions.InputTopology switch
            {
                InputTopology.Points => (OutputTopology.PointList, 1),
                InputTopology.Lines or InputTopology.LinesAdjacency => (OutputTopology.LineStrip, 2),
                _ => (OutputTopology.TriangleStrip, 3),
            };

            AttributeUsage attributeUsage = new(GpuAccessor);
            ResourceManager resourceManager = new(ShaderStage.Geometry, GpuAccessor);

            EmitterContext context = new();

            for (int v = 0; v < maxOutputVertices; v++)
            {
                for (int outAttrsMask = outputAttributesMask; outAttrsMask != 0; )
                {
                    int attrIndex = BitOperations.TrailingZeroCount(outAttrsMask);

                    outAttrsMask &= ~(1 << attrIndex);

                    for (int c = 0; c < 4; c++)
                    {
                        int attr = AttributeConsts.UserAttributeBase + attrIndex * 16 + c * 4;

                        Operand value = context.Load(StorageKind.Input, IoVariable.UserDefined, Const(attrIndex), Const(v), Const(c));

                        if (attr == layerOutputAttr)
                        {
                            context.Store(StorageKind.Output, IoVariable.Layer, null, value);
                        }
                        else
                        {
                            context.Store(StorageKind.Output, IoVariable.UserDefined, null, Const(attrIndex), Const(c), value);
                        }
                    }
                }

                for (int c = 0; c < 4; c++)
                {
                    Operand value = context.Load(StorageKind.Input, IoVariable.Position, Const(v), Const(c));

                    context.Store(StorageKind.Output, IoVariable.Position, null, Const(c), value);
                }

                context.EmitVertex();
            }

            context.EndPrimitive();

            Function function = MainFunction(context);

            ShaderDefinitions definitions = new(
                ShaderStage.Geometry,
                GpuAccessor.QueryGraphicsState(),
                false,
                1,
                outputTopology,
                maxOutputVertices);

            return Generate(new[] { function }, attributeUsage, definitions, definitions, resourceManager, FeatureFlags.RtLayer, 0);
        }

        /// <summary>The emitted operations as the only function, main (no SSA or passes: the code is already final).</summary>
        private static Function MainFunction(EmitterContext context)
        {
            ControlFlowGraph cfg = ControlFlowGraph.Create(context.GetOperations());

            return new Function(cfg.Blocks, "main", false, 0, 0);
        }
    }
}
