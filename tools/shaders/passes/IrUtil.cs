// Small IR helpers shared by our passes and the translator's transforms: input-load tests, "all sources are the same value",
// finding which phi source reaches a block under the same branch condition, and node deletion.
//
// Derived from Ryujinx's Translation/Optimizations/Utils (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class IrUtil
    {
        // A load from a shader input (any variable).
        public static bool IsInputLoad(INode node)
        {
            return node is Operation op && op.Inst == IrOp.Load && op.StorageKind == StorageKind.Input;
        }

        // A load of one element of one input variable, both given as constants.
        public static bool IsInputLoad(INode node, IoVariable variable, int element)
        {
            if (node is not Operation op || op.Inst != IrOp.Load || op.StorageKind != StorageKind.Input || op.SourcesCount != 2)
            {
                return false;
            }

            Operand var = op.GetSource(0);
            Operand elem = op.GetSource(1);

            return var.Type == OperandType.Constant && (IoVariable)var.Value == variable &&
                   elem.Type == OperandType.Constant && elem.Value == element;
        }

        // True when every source of the node is the same value: the same operand, or equal constants / constant-buffer slots.
        public static bool AreAllSourcesTheSameOperand(INode node)
        {
            Operand first = node.GetSource(0);

            for (int i = 1; i < node.SourcesCount; i++)
            {
                if (!SameValue(first, node.GetSource(i)))
                {
                    return false;
                }
            }

            return true;
        }

        // Follows a phi back to the source that is live under the branch condition the block shares with the phi's
        // predecessor (latest predecessor first, one level of nested phis). A phi whose other sources are all undefined
        // gives its one defined source. Otherwise returns the operand itself.
        public static Operand FindLastOperation(Operand source, BasicBlock block, bool recurse = true)
        {
            if (source.AsgOp is not PhiNode phi)
            {
                return source;
            }

            int undefined = 0;

            for (int i = phi.SourcesCount - 1; i >= 0; i--)
            {
                Operand phiSource = phi.GetSource(i);

                if (SameBranchCondition(block, phi.GetBlock(i)))
                {
                    return phiSource;
                }

                if (recurse && phiSource.AsgOp is PhiNode)
                {
                    Operand nested = FindLastOperation(phiSource, block, false);

                    if (nested != phiSource)
                    {
                        return nested;
                    }
                }
                else if (phiSource.Type == OperandType.Undefined)
                {
                    undefined++;
                }
            }

            if (undefined == phi.SourcesCount - 1)
            {
                for (int i = phi.SourcesCount - 1; i >= 0; i--)
                {
                    Operand phiSource = phi.GetSource(i);

                    if (phiSource.Type != OperandType.Undefined)
                    {
                        return phiSource;
                    }
                }
            }

            return source;
        }

        // Unlinks the node and clears its sources and destination, so its operands' use lists drop it.
        public static void DeleteNode(LinkedListNode<INode> node, Operation operation)
        {
            node.List.Remove(node);

            for (int i = 0; i < operation.SourcesCount; i++)
            {
                operation.SetSource(i, null);
            }

            operation.Dest = null;
        }

        private static bool SameValue(Operand x, Operand y)
        {
            if (x.Type != y.Type || x.Value != y.Value)
            {
                return false;
            }

            return x == y || x.Type == OperandType.Constant || x.Type == OperandType.ConstantBuffer;
        }

        private static bool SameSources(Operation x, Operation y)
        {
            if (x.SourcesCount != y.SourcesCount)
            {
                return false;
            }

            for (int i = 0; i < x.SourcesCount; i++)
            {
                if (!SameValue(x.GetSource(i), y.GetSource(i)))
                {
                    return false;
                }
            }

            return true;
        }

        // The conditional branch of a predecessor that falls through into the block (first such predecessor), or null.
        private static Operation FallThroughBranch(BasicBlock block)
        {
            foreach (BasicBlock pred in block.Predecessors)
            {
                if (pred.Operations.Count > 0 &&
                    pred.GetLastOp() is Operation last &&
                    (last.Inst == IrOp.BranchIfFalse || last.Inst == IrOp.BranchIfTrue) &&
                    pred.Next == block)
                {
                    return last;
                }
            }

            return null;
        }

        // Both blocks are entered by falling through the same kind of conditional branch on the same condition
        // (the same operand, or the same instruction on the same values). Only the nearest branch is checked.
        private static bool SameBranchCondition(BasicBlock current, BasicBlock query)
        {
            Operation a = FallThroughBranch(current);
            Operation b = FallThroughBranch(query);

            if (a == null || b == null || a.Inst != b.Inst)
            {
                return false;
            }

            Operand ca = a.GetSource(0);
            Operand cb = b.GetSource(0);

            return ca == cb ||
                   (ca.AsgOp is Operation opA && cb.AsgOp is Operation opB && opA.Inst == opB.Inst && SameSources(opA, opB));
        }
    }
}
