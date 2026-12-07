// Keeps small division-by-zero guards exact on hosts that run fragment shaders at reduced precision: in 1 / (x + c), the add
// is marked precise, so a small bias c is not rounded away and the division can't become 1 / 0.
//
// Derived from Ryujinx's Translation/Transforms/ForcePreciseEnable (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class ForcePreciseEnable : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return stage == ShaderStage.Fragment && gpuAccessor.QueryHostReducedPrecision();
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation division = (Operation)node.Value;

            if (division.Inst != (IrOp.FP32 | IrOp.Divide))
            {
                return node;
            }

            Operand numerator = division.GetSource(0);

            if (numerator.Type == OperandType.Constant &&
                numerator.AsFloat() == 1f &&
                division.GetSource(1).AsgOp is Operation add &&
                add.Inst == (IrOp.FP32 | IrOp.Add) &&
                add.GetSource(1).Type == OperandType.Constant)
            {
                add.ForcePrecise = true;
            }

            return node;
        }
    }
}
