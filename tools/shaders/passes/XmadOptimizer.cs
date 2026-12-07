// XMAD folding: Maxwell has no 32-bit integer multiply, so compilers spell x * y (+ z) as 16-bit XMAD partial products. This
// pass finds those sequences (as the XMAD emitter lowers them to the IR) and puts back a single Multiply (and Add); the partial
// products are left to dead-code removal. Two spellings are matched:
//   32x32: ((xHigh * (lowTimesHigh >> 16)) << 16) + (lowTimesLow + (lowTimesHigh << 16)),
//          lowTimesHigh = ((xLow * yHigh) & 0xFFFF) | (y << 16)
//   32x16 with a 16-bit constant y: ((xHigh * yLow) << 16) + lowTimesLow
// where lowTimesLow = xLow * yLow, optionally + z, and a "copy" (Copy, or Add of constant 0) may stand between the pieces.
//
// Derived from Ryujinx's Translation/Optimizations/XmadOptimizer (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results. That includes its null dereferences: a partial match whose expected shift or mask is missing at a few places throws
// (see the comments there), which fails the translation as before.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class XmadOptimizer
    {
        public static void RunPass(BasicBlock block)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is not Operation operation || !TryMatch(operation, out Operand x, out Operand y, out Operand addend))
                {
                    continue;
                }

                LinkedListNode<INode> last;

                if (addend != null)
                {
                    Operand product = OperandHelper.Local();

                    last = block.Operations.AddAfter(node, new Operation(IrOp.Multiply, product, x, y));
                    last = block.Operations.AddAfter(last, new Operation(IrOp.Add, operation.Dest, product, addend));
                }
                else
                {
                    last = block.Operations.AddAfter(node, new Operation(IrOp.Multiply, operation.Dest, x, y));
                }

                Optimizer.RemoveNode(block, node);

                // Carry on after the inserted operations.
                node = last;
            }
        }

        private static bool TryMatch(Operation operation, out Operand x, out Operand y, out Operand addend)
        {
            return TryMatch32x32(operation, out x, out y, out addend) ||
                   TryMatch32x16(operation, out x, out y, out addend);
        }

        // sum = highTimesHigh + (lowTimesLow + (lowTimesHigh << 16))
        private static bool TryMatch32x32(Operation sum, out Operand x, out Operand y, out Operand addend)
        {
            x = null;
            y = null;
            addend = null;

            if (sum.Inst != IrOp.Add)
            {
                return false;
            }

            Operand highTimesHigh = sum.GetSource(0);

            if (sum.GetSource(1).AsgOp is not Operation lowSum || lowSum.Inst != IrOp.Add)
            {
                return false;
            }

            if (SkipCopies(lowSum.GetSource(0)).AsgOp is not Operation lowTimesLowOp ||
                !MatchLowTimesLow(lowTimesLowOp, out x, out y, out addend))
            {
                return false;
            }

            // Throws when lowSum's second source is not a shift left by 16 (SkipCopies of null).
            Operand lowTimesHigh = SkipCopies(ShiftedBy16(lowSum.GetSource(1), IrOp.ShiftLeft));

            return lowTimesHigh.AsgOp is Operation lowTimesHighOp &&
                   MatchLowTimesHigh(lowTimesHighOp, x, y) &&
                   highTimesHigh.AsgOp is Operation highTimesHighOp &&
                   MatchHighTimesHigh(highTimesHighOp, x, lowTimesHigh);
        }

        // sum = highTimesLow + lowTimesLow, y a constant that fits in 16 bits.
        private static bool TryMatch32x16(Operation sum, out Operand x, out Operand y, out Operand addend)
        {
            x = null;
            y = null;
            addend = null;

            if (sum.Inst != IrOp.Add)
            {
                return false;
            }

            Operand highTimesLow = sum.GetSource(0);

            if (SkipCopies(sum.GetSource(1)).AsgOp is not Operation lowTimesLowOp ||
                !MatchLowTimesLow(lowTimesLowOp, out x, out y, out addend))
            {
                return false;
            }

            return highTimesLow.AsgOp is Operation highTimesLowOp &&
                   MatchHighTimesLow(highTimesLowOp, x, y) &&
                   y.Type == OperandType.Constant && (ushort)y.Value == y.Value;
        }

        // (x & 0xFFFF) * (y & 0xFFFF), or that plus an addend (the multiply as the Add's first source, of any instruction
        // until checked below). Gives x, y and the addend (null without).
        private static bool MatchLowTimesLow(Operation operation, out Operand x, out Operand y, out Operand addend)
        {
            x = null;
            y = null;
            addend = null;

            if (operation.Inst == IrOp.Add)
            {
                if (operation.GetSource(0).AsgOp is not Operation multiply)
                {
                    return false;
                }

                addend = operation.GetSource(1);
                operation = multiply;
            }

            if (operation.Inst != IrOp.Multiply)
            {
                return false;
            }

            Operand xLow = Masked16(operation.GetSource(0));
            Operand yLow = Masked16(operation.GetSource(1));

            if (xLow == null || yLow == null)
            {
                return false;
            }

            x = xLow;
            y = yLow;

            return true;
        }

        // ((x & 0xFFFF) * (y >> 16)) & 0xFFFF | (y << 16)
        private static bool MatchLowTimesHigh(Operation operation, Operand x, Operand y)
        {
            if (operation.Inst != IrOp.BitwiseOr)
            {
                return false;
            }

            Operand product = Masked16(operation.GetSource(0));

            return product != null &&
                   SkipCopies(product).AsgOp is Operation multiply && multiply.Inst == IrOp.Multiply &&
                   Masked16(multiply.GetSource(0)) == x &&
                   ShiftedBy16(multiply.GetSource(1), IrOp.ShiftRightU32) == y &&
                   ShiftedBy16(operation.GetSource(1), IrOp.ShiftLeft) == y;
        }

        // ((x >> 16) * (y & 0xFFFF)) << 16, y compared by value (it is a constant in the 32x16 form).
        private static bool MatchHighTimesLow(Operation operation, Operand x, Operand y)
        {
            if (operation.Inst != IrOp.ShiftLeft || !IsConst(operation.GetSource(1), 16) ||
                operation.GetSource(0).AsgOp is not Operation multiply || multiply.Inst != IrOp.Multiply ||
                ShiftedBy16(multiply.GetSource(0), IrOp.ShiftRightU32) != x)
            {
                return false;
            }

            // Throws when the multiply's second source is not masked (yLow null).
            Operand yLow = Masked16(multiply.GetSource(1));

            return yLow.Type == y.Type && yLow.Value == y.Value;
        }

        // ((x >> 16) * (lowTimesHigh >> 16)) << 16
        private static bool MatchHighTimesHigh(Operation operation, Operand x, Operand lowTimesHigh)
        {
            if (operation.Inst != IrOp.ShiftLeft || !IsConst(operation.GetSource(1), 16) ||
                operation.GetSource(0).AsgOp is not Operation multiply || multiply.Inst != IrOp.Multiply ||
                ShiftedBy16(multiply.GetSource(0), IrOp.ShiftRightU32) != x)
            {
                return false;
            }

            // Throws when the multiply's second source is not a shift right by 16 (SkipCopies of null).
            return SkipCopies(ShiftedBy16(multiply.GetSource(1), IrOp.ShiftRightU32)) == lowTimesHigh;
        }

        // v for a value made as v & 0xFFFF, else null.
        private static Operand Masked16(Operand value)
        {
            return value.AsgOp is Operation mask && mask.Inst == IrOp.BitwiseAnd && IsConst(mask.GetSource(1), ushort.MaxValue)
                ? mask.GetSource(0)
                : null;
        }

        // v for a value made as v shifted by 16 with the given shift, else null.
        private static Operand ShiftedBy16(Operand value, IrOp shift)
        {
            return value.AsgOp is Operation shiftOp && shiftOp.Inst == shift && IsConst(shiftOp.GetSource(1), 16)
                ? shiftOp.GetSource(0)
                : null;
        }

        // Follows Copy and "Add of constant 0" back to the value copied. Not null-safe on purpose (see the callers).
        private static Operand SkipCopies(Operand value)
        {
            while (value.AsgOp is Operation operation &&
                   (operation.Inst == IrOp.Copy || (operation.Inst == IrOp.Add && IsConst(operation.GetSource(1), 0))))
            {
                value = operation.GetSource(0);
            }

            return value;
        }

        private static bool IsConst(Operand operand, int value)
        {
            return operand.Type == OperandType.Constant && operand.Value == value;
        }
    }
}
