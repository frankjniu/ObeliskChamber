// Our SPIR-V back end: one IR operation to SPIR-V. Arithmetic, logic, conversions, control transfers, subgroup operations and
// barriers are here; memory access is in Memory.cs and textures and images in Textures.cs.
//
// Output order and ids match Ryujinx's CodeGen/Spirv Instructions (MIT), which this replaced (Emitter.cs has the rule): note
// that some operations create their result type before reading their operands and others after, and that integer constants of
// the same value but a different literal kind (int vs uint) are different constants. Both are kept as they were.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using Nx.Shaders.Spirv;
using System;
using System.Diagnostics;
using static Spv.Specification;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;
using SpvId = Nx.Shaders.Spirv.Instruction;
using Unary = System.Func<Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction>;
using Binary = System.Func<Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction>;
using Ternary = System.Func<Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction, Nx.Shaders.Spirv.Instruction>;

namespace Nx.Shaders.Backend
{
    static class Operations
    {
        public const MemorySemanticsMask DefaultMemorySemantics =
            MemorySemanticsMask.ImageMemory |
            MemorySemanticsMask.AtomicCounterMemory |
            MemorySemanticsMask.WorkgroupMemory |
            MemorySemanticsMask.UniformMemory |
            MemorySemanticsMask.AcquireRelease;

        public static Value Emit(Emitter e, AstOperation op)
        {
            switch (op.Inst & IrOp.Mask)
            {
                // Arithmetic. Float forms get NoContraction unless the host allows reduced precision (see FloatResult).
                case IrOp.Absolute: return Unary1(e, op, e.GlslFAbs, e.GlslSAbs);
                case IrOp.Add: return Binary2(e, op, e.FAdd, e.IAdd);
                case IrOp.Subtract: return Binary2(e, op, e.FSub, e.ISub);
                case IrOp.Multiply: return Binary2(e, op, e.FMul, e.IMul);
                case IrOp.Divide: return Binary2(e, op, e.FDiv, e.SDiv);
                case IrOp.Modulo: return Binary2(e, op, e.FMod, null);
                case IrOp.Negate: return Unary1(e, op, e.FNegate, e.SNegate);
                case IrOp.Minimum: return Binary2(e, op, e.GlslFMin, e.GlslSMin);
                case IrOp.Maximum: return Binary2(e, op, e.GlslFMax, e.GlslSMax);
                case IrOp.MinimumU32: return BinaryU32(e, op, e.GlslUMin);
                case IrOp.MaximumU32: return BinaryU32(e, op, e.GlslUMax);
                case IrOp.Clamp: return Ternary3(e, op, e.GlslFClamp, e.GlslSClamp);
                case IrOp.ClampU32: return TernaryU32(e, op, e.GlslUClamp);
                case IrOp.FusedMultiplyAdd: return Ternary3(e, op, e.GlslFma, null);
                case IrOp.MultiplyHighS32: return MultiplyHigh(e, op, signed: true);
                case IrOp.MultiplyHighU32: return MultiplyHigh(e, op, signed: false);

                // Float functions (GLSL.std.450).
                case IrOp.Ceiling: return Unary1(e, op, e.GlslCeil, null);
                case IrOp.Floor: return Unary1(e, op, e.GlslFloor, null);
                case IrOp.Round: return Unary1(e, op, e.GlslRoundEven, null);
                case IrOp.Truncate: return Unary1(e, op, e.GlslTrunc, null);
                case IrOp.Sine: return Unary1(e, op, e.GlslSin, null);
                case IrOp.Cosine: return Unary1(e, op, e.GlslCos, null);
                case IrOp.ExponentB2: return Unary1(e, op, e.GlslExp2, null);
                case IrOp.LogarithmB2: return Unary1(e, op, e.GlslLog2, null);
                case IrOp.SquareRoot: return Unary1(e, op, e.GlslSqrt, null);
                case IrOp.ReciprocalSquareRoot: return Unary1(e, op, e.GlslInverseSqrt, null);
                case IrOp.Ddx: return UnaryF32(e, op, e.DPdx);
                case IrOp.Ddy: return UnaryF32(e, op, e.DPdy);
                case IrOp.IsNan: return IsNan(e, op);

                // Bits.
                case IrOp.BitwiseAnd: return BinaryS32(e, op, e.BitwiseAnd);
                case IrOp.BitwiseOr: return BinaryS32(e, op, e.BitwiseOr);
                case IrOp.BitwiseExclusiveOr: return BinaryS32(e, op, e.BitwiseXor);
                case IrOp.BitwiseNot: return UnaryS32(e, op, e.Not);
                case IrOp.ShiftLeft: return BinaryS32(e, op, e.ShiftLeftLogical);
                case IrOp.ShiftRightS32: return BinaryS32(e, op, e.ShiftRightArithmetic);
                case IrOp.ShiftRightU32: return BinaryS32(e, op, e.ShiftRightLogical);
                case IrOp.BitCount: return UnaryS32(e, op, e.BitCount);
                case IrOp.BitfieldReverse: return UnaryS32(e, op, e.BitReverse);
                case IrOp.BitfieldExtractS32: return BitfieldExtractS32(e, op);
                case IrOp.BitfieldExtractU32: return TernaryU32(e, op, e.BitFieldUExtract);
                case IrOp.BitfieldInsert: return BitfieldInsert(e, op);
                case IrOp.FindLSB: return FindBit(e, op, AggregateType.U32, e.GlslFindILsb);
                case IrOp.FindMSBS32: return FindBit(e, op, AggregateType.S32, e.GlslFindSMsb);
                case IrOp.FindMSBU32: return FindBit(e, op, AggregateType.U32, e.GlslFindUMsb);

                // Logic and comparisons.
                case IrOp.LogicalAnd: return BinaryBool(e, op, e.LogicalAnd);
                case IrOp.LogicalOr: return BinaryBool(e, op, e.LogicalOr);
                case IrOp.LogicalExclusiveOr: return BinaryBool(e, op, e.LogicalNotEqual);
                case IrOp.LogicalNot: return new Value(AggregateType.Bool, e.LogicalNot(e.Bool(), e.Bool(op.GetSource(0))));
                case IrOp.CompareEqual: return Compare(e, op, e.FOrdEqual, e.IEqual);
                case IrOp.CompareNotEqual: return Compare(e, op, e.FOrdNotEqual, e.INotEqual);
                case IrOp.CompareLess: return Compare(e, op, e.FOrdLessThan, e.SLessThan);
                case IrOp.CompareLessOrEqual: return Compare(e, op, e.FOrdLessThanEqual, e.SLessThanEqual);
                case IrOp.CompareGreater: return Compare(e, op, e.FOrdGreaterThan, e.SGreaterThan);
                case IrOp.CompareGreaterOrEqual: return Compare(e, op, e.FOrdGreaterThanEqual, e.SGreaterThanEqual);
                case IrOp.CompareLessU32: return CompareU32(e, op, e.ULessThan);
                case IrOp.CompareLessOrEqualU32: return CompareU32(e, op, e.ULessThanEqual);
                case IrOp.CompareGreaterU32: return CompareU32(e, op, e.UGreaterThan);
                case IrOp.CompareGreaterOrEqualU32: return CompareU32(e, op, e.UGreaterThanEqual);
                case IrOp.ConditionalSelect: return Select(e, op);

                // Conversions.
                case IrOp.ConvertFP32ToFP64: return new Value(AggregateType.FP64, e.FConvert(e.F64(), e.F32(op.GetSource(0))));
                case IrOp.ConvertFP64ToFP32: return new Value(AggregateType.FP32, e.FConvert(e.F32(), e.F64(op.GetSource(0))));
                case IrOp.ConvertFP32ToS32: return new Value(AggregateType.S32, e.ConvertFToS(e.S32(), e.F32(op.GetSource(0))));
                case IrOp.ConvertFP64ToS32: return new Value(AggregateType.S32, e.ConvertFToS(e.S32(), e.F64(op.GetSource(0))));
                case IrOp.ConvertFP32ToU32: return new Value(AggregateType.U32, e.ConvertFToU(e.U32(), e.F32(op.GetSource(0))));
                case IrOp.ConvertFP64ToU32: return new Value(AggregateType.U32, e.ConvertFToU(e.U32(), e.F64(op.GetSource(0))));
                case IrOp.ConvertS32ToFP32: return new Value(AggregateType.FP32, e.ConvertSToF(e.F32(), e.S32(op.GetSource(0))));
                case IrOp.ConvertS32ToFP64: return new Value(AggregateType.FP64, e.ConvertSToF(e.F64(), e.S32(op.GetSource(0))));
                case IrOp.ConvertU32ToFP32: return new Value(AggregateType.FP32, e.ConvertUToF(e.F32(), e.U32(op.GetSource(0))));
                case IrOp.ConvertU32ToFP64: return new Value(AggregateType.FP64, e.ConvertUToF(e.F64(), e.U32(op.GetSource(0))));
                case IrOp.PackDouble2x32: return Pack(e, op, AggregateType.U32, AggregateType.FP64, e.GlslPackDouble2x32);
                case IrOp.PackHalf2x16: return Pack(e, op, AggregateType.FP32, AggregateType.U32, e.GlslPackHalf2x16);
                case IrOp.UnpackDouble2x32: return Unpack(e, op, AggregateType.FP64, AggregateType.U32, e.GlslUnpackDouble2x32);
                case IrOp.UnpackHalf2x16: return Unpack(e, op, AggregateType.U32, AggregateType.FP32, e.GlslUnpackHalf2x16);
                case IrOp.VectorExtract: return VectorExtract(e, op);

                // Calls and control transfers.
                case IrOp.Call: return Call(e, op);
                case IrOp.Return: return Return(e, op);
                case IrOp.Discard: e.Kill(); return Value.None;
                case IrOp.LoopBreak: e.Branch(e.NextLabel(EnclosingLoop(e).Parent)); return Value.None;
                case IrOp.LoopContinue: e.Branch(e.Loops[EnclosingLoop(e)].Continue); return Value.None;
                case IrOp.Comment: return Value.None;

                // Geometry, interlock, barriers.
                case IrOp.EmitVertex: e.EmitVertex(); return Value.None;
                case IrOp.EndPrimitive: e.EndPrimitive(); return Value.None;
                case IrOp.FSIBegin: if (e.Host.SupportsFragmentShaderInterlock) { e.BeginInvocationInterlockEXT(); } return Value.None;
                case IrOp.FSIEnd: if (e.Host.SupportsFragmentShaderInterlock) { e.EndInvocationInterlockEXT(); } return Value.None;
                case IrOp.Barrier: return Barrier(e);
                case IrOp.GroupMemoryBarrier: return MemoryBarrier(e, Scope.Workgroup);
                case IrOp.MemoryBarrier: return MemoryBarrier(e, Scope.Device);

                // Subgroup.
                case IrOp.Ballot: return Ballot(e, op);
                case IrOp.VoteAll: return Vote(e, op, e.GroupNonUniformAll);
                case IrOp.VoteAny: return Vote(e, op, e.GroupNonUniformAny);
                case IrOp.VoteAllEqual: return Vote(e, op, e.GroupNonUniformAllEqual);
                case IrOp.Shuffle: return Shuffle(e, op, e.GroupNonUniformShuffle);
                case IrOp.ShuffleDown: return Shuffle(e, op, e.GroupNonUniformShuffleDown);
                case IrOp.ShuffleUp: return Shuffle(e, op, e.GroupNonUniformShuffleUp);
                case IrOp.ShuffleXor: return Shuffle(e, op, e.GroupNonUniformShuffleXor);
                case IrOp.SwizzleAdd: return SwizzleAdd(e, op);

                // Memory.
                case IrOp.Load: return Memory.Load(e, op);
                case IrOp.Store: return Memory.Store(e, op);
                case IrOp.AtomicAdd: return Memory.Atomic(e, op, e.AtomicIAdd);
                case IrOp.AtomicAnd: return Memory.Atomic(e, op, e.AtomicAnd);
                case IrOp.AtomicOr: return Memory.Atomic(e, op, e.AtomicOr);
                case IrOp.AtomicXor: return Memory.Atomic(e, op, e.AtomicXor);
                case IrOp.AtomicSwap: return Memory.Atomic(e, op, e.AtomicExchange);
                case IrOp.AtomicMinS32: return Memory.Atomic(e, op, e.AtomicSMin);
                case IrOp.AtomicMinU32: return Memory.Atomic(e, op, e.AtomicUMin);
                case IrOp.AtomicMaxS32: return Memory.Atomic(e, op, e.AtomicSMax);
                case IrOp.AtomicMaxU32: return Memory.Atomic(e, op, e.AtomicUMax);
                case IrOp.AtomicCompareAndSwap: return Memory.AtomicCompareAndSwap(e, op);

                // Textures and images.
                case IrOp.TextureSample: return Textures.Sample(e, (AstTextureOperation)op);
                case IrOp.Lod: return Textures.QueryLod(e, (AstTextureOperation)op);
                case IrOp.TextureQuerySamples: return Textures.QuerySamples(e, (AstTextureOperation)op);
                case IrOp.TextureQuerySize: return Textures.QuerySize(e, (AstTextureOperation)op);
                case IrOp.ImageLoad: return Textures.ImageLoad(e, (AstTextureOperation)op);
                case IrOp.ImageStore: return Textures.ImageStore(e, (AstTextureOperation)op);
                case IrOp.ImageAtomic: return Textures.ImageAtomic(e, (AstTextureOperation)op);
            }

            throw new NotImplementedException(op.Inst.ToString());
        }

        // ---- typed helpers: the IR type comes from the FP64/FP32 flags of the operation, otherwise S32 -------------------------

        private static bool IsF64(AstOperation op) => op.Inst.HasFlag(IrOp.FP64);
        private static bool IsF32(AstOperation op) => op.Inst.HasFlag(IrOp.FP32);

        /// <summary>Float results are exact (NoContraction) unless the host allows reduced precision and the op isn't forced precise.</summary>
        private static Value FloatResult(Emitter e, AstOperation op, AggregateType type, SpvId result)
        {
            if (!e.Host.ReducedPrecision || op.ForcePrecise)
            {
                e.Decorate(result, Decoration.NoContraction);
            }

            return new Value(type, result);
        }

        private static Value Unary1(Emitter e, AstOperation op, Unary f, Unary i)
        {
            IAstNode a = op.GetSource(0);

            if (IsF64(op)) return new Value(AggregateType.FP64, f(e.F64(), e.F64(a)));
            if (IsF32(op)) return new Value(AggregateType.FP32, f(e.F32(), e.F32(a)));
            return new Value(AggregateType.S32, i(e.S32(), e.S32(a)));
        }

        private static Value UnaryF32(Emitter e, AstOperation op, Unary f) => new(AggregateType.FP32, f(e.F32(), e.F32(op.GetSource(0))));

        private static Value UnaryS32(Emitter e, AstOperation op, Unary f) => new(AggregateType.S32, f(e.S32(), e.S32(op.GetSource(0))));

        private static Value Binary2(Emitter e, AstOperation op, Binary f, Binary i)
        {
            IAstNode a = op.GetSource(0);
            IAstNode b = op.GetSource(1);

            if (IsF64(op)) return FloatResult(e, op, AggregateType.FP64, f(e.F64(), e.F64(a), e.F64(b)));
            if (IsF32(op)) return FloatResult(e, op, AggregateType.FP32, f(e.F32(), e.F32(a), e.F32(b)));
            return new Value(AggregateType.S32, i(e.S32(), e.S32(a), e.S32(b)));
        }

        private static Value BinaryS32(Emitter e, AstOperation op, Binary f) =>
            new(AggregateType.S32, f(e.S32(), e.S32(op.GetSource(0)), e.S32(op.GetSource(1))));

        private static Value BinaryU32(Emitter e, AstOperation op, Binary f) =>
            new(AggregateType.U32, f(e.U32(), e.U32(op.GetSource(0)), e.U32(op.GetSource(1))));

        private static Value BinaryBool(Emitter e, AstOperation op, Binary f) =>
            new(AggregateType.Bool, f(e.Bool(), e.Bool(op.GetSource(0)), e.Bool(op.GetSource(1))));

        private static Value Ternary3(Emitter e, AstOperation op, Ternary f, Ternary i)
        {
            IAstNode a = op.GetSource(0);
            IAstNode b = op.GetSource(1);
            IAstNode c = op.GetSource(2);

            if (IsF64(op)) return FloatResult(e, op, AggregateType.FP64, f(e.F64(), e.F64(a), e.F64(b), e.F64(c)));
            if (IsF32(op)) return FloatResult(e, op, AggregateType.FP32, f(e.F32(), e.F32(a), e.F32(b), e.F32(c)));
            return new Value(AggregateType.S32, i(e.S32(), e.S32(a), e.S32(b), e.S32(c)));
        }

        private static Value TernaryU32(Emitter e, AstOperation op, Ternary f) =>
            new(AggregateType.U32, f(e.U32(), e.U32(op.GetSource(0)), e.U32(op.GetSource(1)), e.U32(op.GetSource(2))));

        private static Value BitfieldExtractS32(Emitter e, AstOperation op) =>
            new(AggregateType.S32, e.BitFieldSExtract(e.S32(), e.S32(op.GetSource(0)), e.U32(op.GetSource(1)), e.U32(op.GetSource(2))));

        private static Value BitfieldInsert(Emitter e, AstOperation op) =>
            new(AggregateType.U32, e.BitFieldInsert(e.U32(),
                e.U32(op.GetSource(0)), e.U32(op.GetSource(1)), e.U32(op.GetSource(2)), e.U32(op.GetSource(3))));

        /// <summary>FindILsb/FindSMsb/FindUMsb: the operand is read before the result type is named.</summary>
        private static Value FindBit(Emitter e, AstOperation op, AggregateType sourceType, Unary f)
        {
            SpvId source = e.Get(sourceType, op.GetSource(0));
            return new Value(AggregateType.U32, f(e.U32(), source));
        }

        private static Value IsNan(Emitter e, AstOperation op)
        {
            IAstNode a = op.GetSource(0);
            return new Value(AggregateType.Bool, IsF64(op) ? e.IsNan(e.Bool(), e.F64(a)) : e.IsNan(e.Bool(), e.F32(a)));
        }

        private static Value MultiplyHigh(Emitter e, AstOperation op, bool signed)
        {
            IAstNode a = op.GetSource(0);
            IAstNode b = op.GetSource(1);

            if (signed)
            {
                SpvId pair = e.TypeStruct(false, e.S32(), e.S32());
                SpvId product = e.SMulExtended(pair, e.S32(a), e.S32(b));
                return new Value(AggregateType.S32, e.CompositeExtract(e.S32(), product, 1));
            }
            else
            {
                SpvId pair = e.TypeStruct(false, e.U32(), e.U32());
                SpvId product = e.UMulExtended(pair, e.U32(a), e.U32(b));
                return new Value(AggregateType.U32, e.CompositeExtract(e.U32(), product, 1));
            }
        }

        private static Value Compare(Emitter e, AstOperation op, Binary f, Binary i)
        {
            IAstNode a = op.GetSource(0);
            IAstNode b = op.GetSource(1);

            SpvId result = IsF64(op) ? f(e.Bool(), e.F64(a), e.F64(b))
                         : IsF32(op) ? f(e.Bool(), e.F32(a), e.F32(b))
                         : i(e.Bool(), e.S32(a), e.S32(b));

            return new Value(AggregateType.Bool, result);
        }

        private static Value CompareU32(Emitter e, AstOperation op, Binary f) =>
            new(AggregateType.Bool, f(e.Bool(), e.U32(op.GetSource(0)), e.U32(op.GetSource(1))));

        private static Value Select(Emitter e, AstOperation op)
        {
            SpvId condition = e.Bool(op.GetSource(0));
            IAstNode a = op.GetSource(1);
            IAstNode b = op.GetSource(2);

            if (IsF64(op)) return new Value(AggregateType.FP64, e.Select(e.F64(), condition, e.F64(a), e.F64(b)));
            if (IsF32(op)) return new Value(AggregateType.FP32, e.Select(e.F32(), condition, e.F32(a), e.F32(b)));
            return new Value(AggregateType.S32, e.Select(e.S32(), condition, e.S32(a), e.S32(b)));
        }

        /// <summary>PackDouble2x32 / PackHalf2x16: two scalars into a 2-vector, then the GLSL pack.</summary>
        private static Value Pack(Emitter e, AstOperation op, AggregateType elementType, AggregateType resultType, Unary pack)
        {
            SpvId x = e.Get(elementType, op.GetSource(0));
            SpvId y = e.Get(elementType, op.GetSource(1));
            SpvId vector = e.CompositeConstruct(e.TypeVector(e.TypeOf(elementType), 2), x, y);
            return new Value(resultType, pack(e.TypeOf(resultType), vector));
        }

        /// <summary>UnpackDouble2x32 / UnpackHalf2x16: the GLSL unpack, then the component the operation's index names.</summary>
        private static Value Unpack(Emitter e, AstOperation op, AggregateType sourceType, AggregateType elementType, Unary unpack)
        {
            SpvId value = e.Get(sourceType, op.GetSource(0));
            SpvId vector = unpack(e.TypeVector(e.TypeOf(elementType), 2), value);
            return new Value(elementType, e.CompositeExtract(e.TypeOf(elementType), vector, op.Index));
        }

        private static Value VectorExtract(Emitter e, AstOperation op)
        {
            Value vector = e.GetAsIs(op.GetSource(0));
            AggregateType scalarType = vector.Type & ~AggregateType.ElementCountMask;
            SpvId resultType = e.TypeOf(scalarType);

            SpvId result = op.GetSource(1) is AstOperand { Type: OperandType.Constant } index
                ? e.CompositeExtract(resultType, vector.Id, (LiteralInteger)index.Value)
                : e.VectorExtractDynamic(resultType, vector.Id, e.S32(op.GetSource(1)));

            return new Value(scalarType, result);
        }

        // ---- calls and control transfers ---------------------------------------------------------------------------------------

        /// <summary>Arguments are always locals (the structurizer keeps them so), passed by pointer.</summary>
        private static Value Call(Emitter e, AstOperation op)
        {
            AstOperand target = (AstOperand)op.GetSource(0);
            Debug.Assert(target.Type == OperandType.Constant);

            (StructuredFunction function, SpvId id) = e.GetFunction(target.Value);
            SpvId[] arguments = new SpvId[op.SourcesCount - 1];

            for (int i = 0; i < arguments.Length; i++)
            {
                AstOperand local = (AstOperand)op.GetSource(i + 1);
                Debug.Assert(local.Type == OperandType.LocalVariable);
                arguments[i] = e.LocalPointer(local);
            }

            return new Value(function.ReturnType, e.FunctionCall(e.TypeOf(function.ReturnType), id, arguments));
        }

        private static Value Return(Emitter e, AstOperation op)
        {
            e.MayHaveReturned = true;

            if (op.SourcesCount != 0)
            {
                e.ReturnValue(e.Get(e.CurrentFunction.ReturnType, op.GetSource(0)));
            }
            else
            {
                e.Return();
            }

            return Value.None;
        }

        private static AstBlock EnclosingLoop(Emitter e)
        {
            AstBlock block = e.Block;

            while (block.Type != AstBlockType.DoWhile)
            {
                block = block.Parent;
            }

            return block;
        }

        // ---- barriers ---------------------------------------------------------------------------------------------------------

        private static Value Barrier(Emitter e)
        {
            // A barrier on a possibly divergent path can hang the GPU: without host support for that, it is dropped.
            if (!e.Host.SupportsShaderBarrierDivergence && (e.Block.Type != AstBlockType.Main || e.MayHaveReturned || !e.InMain))
            {
                e.Logger.Log("Shader has barrier on potentially divergent block, the barrier will be removed.");
                return Value.None;
            }

            e.ControlBarrier(
                e.Constant(e.U32(), Scope.Workgroup),
                e.Constant(e.U32(), Scope.Workgroup),
                e.Constant(e.U32(), MemorySemanticsMask.WorkgroupMemory | MemorySemanticsMask.AcquireRelease));

            return Value.None;
        }

        private static Value MemoryBarrier(Emitter e, Scope scope)
        {
            e.MemoryBarrier(e.Constant(e.U32(), scope), e.Constant(e.U32(), DefaultMemorySemantics));
            return Value.None;
        }

        // ---- subgroup ---------------------------------------------------------------------------------------------------------

        private static Value Ballot(Emitter e, AstOperation op)
        {
            SpvId uvec4 = e.TypeVector(e.U32(), 4);
            SpvId scope = e.Constant(e.U32(), Scope.Subgroup);
            SpvId mask = e.GroupNonUniformBallot(uvec4, scope, e.Bool(op.GetSource(0)));
            return new Value(AggregateType.U32, e.CompositeExtract(e.U32(), mask, (LiteralInteger)op.Index));
        }

        private static Value Vote(Emitter e, AstOperation op, Binary vote)
        {
            SpvId scope = e.Constant(e.U32(), Scope.Subgroup);
            return new Value(AggregateType.Bool, vote(e.Bool(), scope, e.Bool(op.GetSource(0))));
        }

        private static Value Shuffle(Emitter e, AstOperation op, Func<SpvId, SpvId, SpvId, SpvId, SpvId> shuffle)
        {
            SpvId value = e.F32(op.GetSource(0));
            SpvId index = e.U32(op.GetSource(1));
            return new Value(AggregateType.FP32, shuffle(e.F32(), e.Constant(e.U32(), (int)Scope.Subgroup), value, index));
        }

        /// <summary>
        /// FSWZADD: x * xLut[i] + y * yLut[i], where i is the 2-bit field of the mask selected by the lane's position in its quad.
        /// </summary>
        private static Value SwizzleAdd(Emitter e, AstOperation op)
        {
            SpvId x = e.F32(op.GetSource(0));
            SpvId y = e.F32(op.GetSource(1));
            SpvId mask = e.U32(op.GetSource(2));

            SpvId vec4 = e.TypeVector(e.F32(), 4);
            SpvId one = e.Constant(e.F32(), 1.0f);
            SpvId minusOne = e.Constant(e.F32(), -1.0f);
            SpvId zero = e.Constant(e.F32(), 0.0f);
            SpvId xLut = e.ConstantComposite(vec4, one, minusOne, one, zero);
            SpvId yLut = e.ConstantComposite(vec4, one, one, minusOne, one);
            SpvId three = e.Constant(e.U32(), 3);

            SpvId lane = Memory.LoadScalarInput(e, IoVariable.SubgroupLaneId);
            SpvId shift = e.BitwiseAnd(e.U32(), lane, three);
            shift = e.ShiftLeftLogical(e.U32(), shift, e.Constant(e.U32(), 1));
            SpvId lut = e.ShiftRightLogical(e.U32(), mask, shift);
            lut = e.BitwiseAnd(e.U32(), lut, three);

            SpvId xFactor = e.VectorExtractDynamic(e.F32(), xLut, lut);
            SpvId yFactor = e.VectorExtractDynamic(e.F32(), yLut, lut);

            SpvId xTerm = e.FMul(e.F32(), x, xFactor);
            SpvId yTerm = e.FMul(e.F32(), y, yFactor);

            return new Value(AggregateType.FP32, e.FAdd(e.F32(), xTerm, yTerm));
        }
    }
}
