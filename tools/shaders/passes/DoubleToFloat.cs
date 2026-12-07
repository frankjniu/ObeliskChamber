// Doubles for hosts without 64-bit floats: FP64 operations become their FP32 forms, and the double pack/unpack operations
// become calls to helper functions that convert between a double's two 32-bit halves and a float.
//
// Derived from Ryujinx's Translation/Optimizations/DoubleToFloat (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class DoubleToFloat
    {
        public static void RunPass(HelperFunctionManager hfm, BasicBlock block)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is Operation operation)
                {
                    node = Lower(hfm, node, operation);
                }
            }
        }

        // Returns the node that now stands where the operation was (the inserted call, or the node itself).
        private static LinkedListNode<INode> Lower(HelperFunctionManager hfm, LinkedListNode<INode> node, Operation operation)
        {
            switch (operation.Inst)
            {
                case IrOp.PackDouble2x32:
                {
                    // float = ConvertDoubleToFloat(low, high)
                    int function = hfm.GetOrCreateFunctionId(HelperFunctionName.ConvertDoubleToFloat);
                    Operand[] args = [Const(function), operation.GetSource(0), operation.GetSource(1)];
                    Operand result = operation.Dest;

                    operation.Dest = null;

                    return ReplaceWithCall(node, operation, result, args);
                }

                case IrOp.UnpackDouble2x32:
                {
                    // ConvertFloatToDouble(float, out low, out high); the operation's index says which half it gave.
                    // The half it didn't give goes to a fresh local nobody reads.
                    int function = hfm.GetOrCreateFunctionId(HelperFunctionName.ConvertFloatToDouble);
                    Operand low = operation.Index == 0 ? operation.Dest : Local();
                    Operand high = operation.Index == 1 ? operation.Dest : Local();

                    operation.Dest = null;

                    Operand[] args = [Const(function), operation.GetSource(0), low, high];

                    return ReplaceWithCall(node, operation, null, args);
                }

                default:
                    operation.TurnDoubleIntoFloat();
                    return node;
            }
        }

        private static LinkedListNode<INode> ReplaceWithCall(LinkedListNode<INode> node, Operation operation, Operand result, Operand[] args)
        {
            LinkedListNode<INode> call = node.List.AddBefore(node, new Operation(IrOp.Call, 0, result, args));

            IrUtil.DeleteNode(node, operation);

            return call;
        }
    }
}
