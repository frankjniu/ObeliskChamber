// Vertex shaders: the NVN driver keeps the draw parameters (base vertex, base instance, draw index) in c[0] at bytes 0x640..0x648 (words 0x190..0x192).
// When the host does not write them there (our runtime passes them to Vulkan instead), reads of those words become loads of the
// matching built-in input. Either way, a shader that reads them is marked as using draw parameters.
//
// Derived from Ryujinx's Translation/Transforms/DrawParametersReplace (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class DrawParametersReplace : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return stage == ShaderStage.Vertex;
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation operation = (Operation)node.Value;

            // (The query is asked for every operation, as before.)
            bool fromBuiltIns = context.GpuAccessor.QueryHasConstantBufferDrawParameters();

            bool usesDrawParameters = fromBuiltIns ? ReplaceWithBuiltIns(node, operation) : ReadsDrawParameter(operation);

            if (usesDrawParameters)
            {
                context.UsedFeatures |= FeatureFlags.DrawParameters;
            }

            return node;
        }

        // The built-in a c[0] word holds, or Invalid when it is not a draw parameter.
        private static IoVariable DrawParameterAt(Operand source)
        {
            if (source.Type != OperandType.ConstantBuffer || source.GetCbufSlot() != 0)
            {
                return IoVariable.Invalid;
            }

            return source.GetCbufOffset() switch
            {
                Constants.NvnBaseVertexByteOffset / 4 => IoVariable.BaseVertex,
                Constants.NvnBaseInstanceByteOffset / 4 => IoVariable.BaseInstance,
                Constants.NvnDrawIndexByteOffset / 4 => IoVariable.DrawIndex,
                _ => IoVariable.Invalid,
            };
        }

        private static bool ReplaceWithBuiltIns(LinkedListNode<INode> node, Operation operation)
        {
            bool replaced = false;

            for (int index = 0; index < operation.SourcesCount; index++)
            {
                IoVariable builtIn = DrawParameterAt(operation.GetSource(index));

                if (builtIn == IoVariable.Invalid)
                {
                    continue;
                }

                Operand value = Local();

                node.List.AddBefore(node, new Operation(IrOp.Load, StorageKind.Input, value, Const((int)builtIn)));

                operation.SetSource(index, value);

                replaced = true;
            }

            return replaced;
        }

        private static bool ReadsDrawParameter(Operation operation)
        {
            for (int index = 0; index < operation.SourcesCount; index++)
            {
                if (DrawParameterAt(operation.GetSource(index)) != IoVariable.Invalid)
                {
                    return true;
                }
            }

            return false;
        }
    }
}
