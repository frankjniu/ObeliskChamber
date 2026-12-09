// Algebraic simplification of one operation: identities (x + 0, x * 1, x & ~0, x | 0, x - 0, x / 1, shifts by 0), absorbing
// constants (x & 0, x | ~0), a select on a constant condition, "comparison != 0" (a comparison already gives 0 or ~0), and the
// XOR swap idiom. Each turns the operation into a copy, which the optimizer then propagates.
//
// Derived from Ryujinx's Translation/Optimizations/Simplification (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class Simplification
    {
        private const int AllOnes = ~0;

        public static void RunPass(Operation operation)
        {
            switch (operation.Inst)
            {
                case IrOp.Add:
                    DropIdentityEitherSide(operation, 0);
                    break;

                case IrOp.Multiply:
                    DropIdentityEitherSide(operation, 1);
                    break;

                case IrOp.BitwiseAnd:
                    SimplifyBitwise(operation, identity: AllOnes, absorbing: 0);
                    break;

                case IrOp.BitwiseOr:
                    SimplifyBitwise(operation, identity: 0, absorbing: AllOnes);
                    break;

                case IrOp.BitwiseExclusiveOr:
                    if (!TryUndoXorSwap(operation))
                    {
                        DropIdentityEitherSide(operation, 0);
                    }

                    break;

                case IrOp.Divide:
                    DropIdentityRight(operation, 1);
                    break;

                case IrOp.Subtract:
                case IrOp.ShiftLeft:
                case IrOp.ShiftRightS32:
                case IrOp.ShiftRightU32:
                    DropIdentityRight(operation, 0);
                    break;

                case IrOp.CompareNotEqual:
                    SimplifyComparisonNotZero(operation);
                    break;

                case IrOp.ConditionalSelect:
                    SimplifyConstantSelect(operation);
                    break;
            }
        }

        // x op identity == x on either side (left checked first); then x op absorbing == absorbing, as a new constant.
        private static void SimplifyBitwise(Operation operation, int identity, int absorbing)
        {
            Operand x = operation.GetSource(0);
            Operand y = operation.GetSource(1);

            if (IsConst(x, identity))
            {
                operation.TurnIntoCopy(y);
            }
            else if (IsConst(y, identity))
            {
                operation.TurnIntoCopy(x);
            }
            else if (IsConst(x, absorbing) || IsConst(y, absorbing))
            {
                operation.TurnIntoCopy(Const(absorbing));
            }
        }

        // Commutative: identity op y == y, x op identity == x.
        private static void DropIdentityEitherSide(Operation operation, int identity)
        {
            Operand x = operation.GetSource(0);
            Operand y = operation.GetSource(1);

            if (IsConst(x, identity))
            {
                operation.TurnIntoCopy(y);
            }
            else if (IsConst(y, identity))
            {
                operation.TurnIntoCopy(x);
            }
        }

        // Not commutative: only x op identity == x.
        private static void DropIdentityRight(Operation operation, int identity)
        {
            if (IsConst(operation.GetSource(1), identity))
            {
                operation.TurnIntoCopy(operation.GetSource(0));
            }
        }

        // The XOR swap, in SSA:
        //   t = a ^ b;  b2 = t ^ b;  a2 = t ^ b2    (this operation is a2)
        // becomes three copies: t = b; b2 = a; a2 = t. XOR commutes, so other spellings exist; only this one is matched.
        private static bool TryUndoXorSwap(Operation a2Op)
        {
            Operand t = a2Op.GetSource(0);
            Operand b2 = a2Op.GetSource(1);

            if (t.AsgOp is not Operation tOp || tOp.Inst != IrOp.BitwiseExclusiveOr ||
                b2.AsgOp is not Operation b2Op || b2Op.Inst != IrOp.BitwiseExclusiveOr ||
                tOp == b2Op)
            {
                return false;
            }

            // b2 must be t ^ b with the same b, and t used only by b2 and this operation.
            if (b2Op.GetSource(0) != t || b2Op.GetSource(1) != tOp.GetSource(1) || t.UseOps.Count != 2)
            {
                return false;
            }

            Operand a = tOp.GetSource(0);
            Operand b = tOp.GetSource(1);

            tOp.TurnIntoCopy(b);
            b2Op.TurnIntoCopy(a);
            a2Op.TurnIntoCopy(tOp.Dest);

            return true;
        }

        // A comparison gives 0 or ~0, so "comparison != 0" (the constant on either side) is the comparison itself.
        private static void SimplifyComparisonNotZero(Operation operation)
        {
            Operand value = operation.GetSource(0);
            Operand zero = operation.GetSource(1);

            if (value.Type == OperandType.Constant)
            {
                (value, zero) = (zero, value);
            }

            if (IsConst(zero, 0) && value.AsgOp is Operation compare && compare.Inst.IsComparison())
            {
                operation.TurnIntoCopy(value);
            }
        }

        // select(constant, a, b) is a when the constant is non-zero, else b.
        private static void SimplifyConstantSelect(Operation operation)
        {
            Operand condition = operation.GetSource(0);

            if (condition.Type == OperandType.Constant)
            {
                operation.TurnIntoCopy(operation.GetSource(condition.Value != 0 ? 1 : 2));
            }
        }

        private static bool IsConst(Operand operand, int value)
        {
            return operand.Type == OperandType.Constant && operand.Value == value;
        }
    }
}
