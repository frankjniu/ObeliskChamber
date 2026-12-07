// Three transforms that replace one operation with a call to a generated helper function (HelperFunctionManager). They are:
// - ShufflePass: warp shuffles (index, down, up, xor) become our portable shuffle helpers, which emulate a 32-lane warp on the
//   host's subgroup size and give the "lane valid" result as an out argument.
// - SharedStoreSmallIntCas: 8- and 16-bit stores to shared memory become a compare-and-swap loop on the 32-bit word, since
//   other invocations may write the rest of the word at the same time (compute only).
// - SharedAtomicSignedCas: signed min/max atomics on shared memory become a compare-and-swap loop, for targets other than
//   SPIR-V (compute only).
//
// Derived from Ryujinx's Translation/Transforms/ShufflePass, SharedStoreSmallIntCas and SharedAtomicSignedCas (MIT,
// Copyright (c) Ryujinx Team and Contributors) with the same results. The helper is registered before the call is built, and
// the call goes in before the old operation is deleted: that order decides function ids and use-list order.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using System.Diagnostics;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class HelperCall
    {
        // Puts "result = call function(args)" where the operation was and deletes the operation; returns the call's node.
        public static LinkedListNode<INode> Replace(LinkedListNode<INode> node, Operation operation, Operand result, Operand[] callArgs)
        {
            LinkedListNode<INode> callNode = node.List.AddBefore(node, new Operation(IrOp.Call, 0, result, callArgs));

            IrUtil.DeleteNode(node, operation);

            return callNode;
        }
    }

    class ShufflePass : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return usedFeatures.HasFlag(FeatureFlags.Shuffle);
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation shuffle = (Operation)node.Value;

            HelperFunctionName helper = shuffle.Inst switch
            {
                IrOp.Shuffle => HelperFunctionName.Shuffle,
                IrOp.ShuffleDown => HelperFunctionName.ShuffleDown,
                IrOp.ShuffleUp => HelperFunctionName.ShuffleUp,
                IrOp.ShuffleXor => HelperFunctionName.ShuffleXor,
                _ => HelperFunctionName.Invalid,
            };

            // Only the full form: value, lane index, clamp/segment mask in; result and "lane valid" out.
            if (helper == HelperFunctionName.Invalid || shuffle.SourcesCount != 3 || shuffle.DestsCount != 2)
            {
                return node;
            }

            int functionId = context.Hfm.GetOrCreateShuffleFunctionId(helper, context.GpuAccessor.QueryHostSubgroupSize());

            Operand result = shuffle.GetDest(0);
            Operand valid = shuffle.GetDest(1);
            Operand value = shuffle.GetSource(0);
            Operand laneIndex = shuffle.GetSource(1);
            Operand mask = shuffle.GetSource(2);

            // The call defines result itself; "valid" becomes its out argument, so the shuffle has to let go of both first.
            shuffle.Dest = null;

            return HelperCall.Replace(node, shuffle, result, [Const(functionId), value, laneIndex, mask, valid]);
        }
    }

    class SharedStoreSmallIntCas : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return stage == ShaderStage.Compute && usedFeatures.HasFlag(FeatureFlags.SharedMemory);
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation store = (Operation)node.Value;

            HelperFunctionName helper;

            switch (store.StorageKind)
            {
                case StorageKind.SharedMemory8:
                    helper = HelperFunctionName.SharedStore8;
                    break;
                case StorageKind.SharedMemory16:
                    helper = HelperFunctionName.SharedStore16;
                    break;
                default:
                    return node;
            }

            if (store.Inst != IrOp.Store)
            {
                return node;
            }

            Operand memoryId = store.GetSource(0);
            Operand byteOffset = store.GetSource(1);
            Operand value = store.GetSource(2);

            Debug.Assert(memoryId.Type == OperandType.Constant);

            int functionId = context.Hfm.GetOrCreateFunctionId(helper, memoryId.Value);

            return HelperCall.Replace(node, store, null, [Const(functionId), byteOffset, value]);
        }
    }

    class SharedAtomicSignedCas : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            // SPIR-V has signed atomic min/max on shared memory.
            return targetLanguage != TargetLanguage.Spirv && stage == ShaderStage.Compute && usedFeatures.HasFlag(FeatureFlags.SharedMemory);
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            Operation atomic = (Operation)node.Value;

            HelperFunctionName helper;

            switch (atomic.Inst)
            {
                case IrOp.AtomicMaxS32:
                    helper = HelperFunctionName.SharedAtomicMaxS32;
                    break;
                case IrOp.AtomicMinS32:
                    helper = HelperFunctionName.SharedAtomicMinS32;
                    break;
                default:
                    return node;
            }

            if (atomic.StorageKind != StorageKind.SharedMemory)
            {
                return node;
            }

            Operand result = atomic.Dest;
            Operand memoryId = atomic.GetSource(0);
            Operand byteOffset = atomic.GetSource(1);
            Operand value = atomic.GetSource(2);

            Debug.Assert(memoryId.Type == OperandType.Constant);

            int functionId = context.Hfm.GetOrCreateFunctionId(helper, memoryId.Value);

            return HelperCall.Replace(node, atomic, result, [Const(functionId), byteOffset, value]);
        }
    }
}
