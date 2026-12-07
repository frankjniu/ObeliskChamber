// For hosts whose drivers mis-compile a dynamically indexed vector in a uniform block: a constant-buffer load of vector
// element [i], with i not a constant, becomes a load of every element and a chain of selects on i.
//
// Derived from Ryujinx's Translation/Transforms/VectorComponentSelect (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class VectorComponentSelect : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return gpuAccessor.QueryHostHasVectorIndexingBug();
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation load = (Operation)node.Value;

            // Sources: binding, field, (array indices...), vector element.
            if (load.Inst != IrOp.Load || load.StorageKind != StorageKind.ConstantBuffer || load.SourcesCount < 3)
            {
                return node;
            }

            Operand binding = load.GetSource(0);
            Operand field = load.GetSource(1);
            Operand element = load.GetSource(load.SourcesCount - 1);

            if (binding.Type != OperandType.Constant || field.Type != OperandType.Constant || element.Type == OperandType.Constant)
            {
                return node;
            }

            BufferDefinition buffer = context.ResourceManager.Properties.ConstantBuffers[binding.Value];
            AggregateType fieldType = buffer.Type.Fields[field.Value].Type;

            int elementCount = (fieldType & AggregateType.ElementCountMask) switch
            {
                AggregateType.Vector2 => 2,
                AggregateType.Vector3 => 3,
                AggregateType.Vector4 => 4,
                _ => 1,
            };

            if (elementCount == 1)
            {
                return node;
            }

            // result = element 0; then for each further element k: result = (i == k) ? element k : result.
            Operand result = null;

            for (int k = 0; k < elementCount; k++)
            {
                Operand value = Local();
                Operand[] sources = new Operand[load.SourcesCount];

                for (int index = 0; index < sources.Length - 1; index++)
                {
                    sources[index] = load.GetSource(index);
                }

                sources[^1] = Const(k);

                node.List.AddBefore(node, new Operation(IrOp.Load, StorageKind.ConstantBuffer, value, sources));

                if (k == 0)
                {
                    result = value;
                    continue;
                }

                Operand isElement = Local();
                Operand selected = Local();

                // Both are built (and register their uses) before either goes in.
                Operation compare = new(IrOp.CompareEqual, isElement, new Operand[] { element, Const(k) });
                Operation select = new(IrOp.ConditionalSelect, selected, new Operand[] { isElement, value, result });

                node.List.AddBefore(node, compare);
                node.List.AddBefore(node, select);

                result = selected;
            }

            load.TurnIntoCopy(result);

            return node;
        }
    }
}
