// The shader's generated helper functions: small IR functions the passes and transforms call instead of expanding an operation
// in place. Each is made once per shader (per name, or per name and shared memory id) when first asked for and appended to the
// shader's function list; its index there is its function id (and so decides its SPIR-V ids). The helpers:
// - ConvertDoubleToFloat / ConvertFloatToDouble: fp64 <-> fp32 on two 32-bit words, for hosts without fp64 (DoubleToFloat).
// - SharedAtomicMinS32 / MaxS32 and SharedStore8 / 16: signed atomics and sub-word stores on shared memory as compare-and-swap
//   loops.
// - Shuffle / ShuffleUp / ShuffleDown / ShuffleXor: Maxwell SHFL semantics (clamp and segment mask, five-bit lane index, the
//   valid flag as a second result), and our former portable-warp-shuffle change: on subgroups wider than 32 the invalid case reads the lane's
//   own value (on 32-wide ones the computed lane is read and the final select drops it), and on subgroups wider than 32 (AMD wave64) the lane id and the shuffle index stay within the lane's 32-lane half.
// - TexelFetchScale / TextureSizeUnscale: resolution scaling of texel fetch coordinates and size queries.
//
// Derived from Ryujinx's Translation/HelperFunctionManager (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results: the same function ids and the same operations in the same order (operations are made in C# argument evaluation
// order, left to right and inner calls first, so every nested call below is part of the output). Kept as it was: the shuffle
// helpers are keyed by name only, so the first subgroup size asked for is used for the whole shader.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Nx.Shaders.Passes
{
    class HelperFunctionManager
    {
        private readonly List<Function> _functions;
        private readonly Dictionary<int, int> _idsByKey = new();
        private readonly ShaderStage _stage;

        public HelperFunctionManager(List<Function> functions, ShaderStage stage)
        {
            _functions = functions;
            _stage = stage;
        }

        /// <summary>Appends a function to the shader's list; returns its id.</summary>
        public int AddFunction(Function function)
        {
            int functionId = _functions.Count;
            _functions.Add(function);

            return functionId;
        }

        public int GetOrCreateFunctionId(HelperFunctionName name)
        {
            return GetOrCreate((int)name, () => Generate(name));
        }

        /// <summary>For the shared memory helpers: one function per name and shared memory id.</summary>
        public int GetOrCreateFunctionId(HelperFunctionName name, int id)
        {
            return GetOrCreate((int)name | (id << 16), () => Generate(name, id));
        }

        public int GetOrCreateShuffleFunctionId(HelperFunctionName name, int subgroupSize)
        {
            return GetOrCreate((int)name, () => GenerateShuffle(name, subgroupSize));
        }

        /// <summary>Bit offset of a byte address within its 32-bit word.</summary>
        public static Operand GetBitOffset(EmitterContext context, Operand offset)
        {
            return context.ShiftLeft(context.BitwiseAnd(offset, Const(3)), Const(3));
        }

        private int GetOrCreate(int key, Func<Function> generate)
        {
            if (!_idsByKey.TryGetValue(key, out int functionId))
            {
                functionId = AddFunction(generate());
                _idsByKey.Add(key, functionId);
            }

            return functionId;
        }

        private static Function Finish(EmitterContext context, string name, bool returnsValue, int inArgs, int outArgs)
        {
            return new Function(ControlFlowGraph.Create(context.GetOperations()).Blocks, name, returnsValue, inArgs, outArgs);
        }

        private Function Generate(HelperFunctionName name)
        {
            return name switch
            {
                HelperFunctionName.ConvertDoubleToFloat => ConvertDoubleToFloat(),
                HelperFunctionName.ConvertFloatToDouble => ConvertFloatToDouble(),
                HelperFunctionName.TexelFetchScale => TexelFetchScale(),
                HelperFunctionName.TextureSizeUnscale => TextureSizeUnscale(),
                _ => throw new ArgumentException($"Invalid function name {name}"),
            };
        }

        private static Function Generate(HelperFunctionName name, int id)
        {
            return name switch
            {
                HelperFunctionName.SharedAtomicMaxS32 => SharedAtomicSigned(id, isMin: false),
                HelperFunctionName.SharedAtomicMinS32 => SharedAtomicSigned(id, isMin: true),
                HelperFunctionName.SharedStore8 => SharedStore(id, 8),
                HelperFunctionName.SharedStore16 => SharedStore(id, 16),
                _ => throw new ArgumentException($"Invalid function name {name}"),
            };
        }

        private static Function GenerateShuffle(HelperFunctionName name, int subgroupSize)
        {
            return name switch
            {
                HelperFunctionName.Shuffle => ShuffleClamped(subgroupSize, "Shuffle",
                    (c, s) => c.BitwiseOr(c.BitwiseAnd(s.Index, c.BitwiseNot(s.SegMask)), s.MinLane)),
                HelperFunctionName.ShuffleDown => ShuffleClamped(subgroupSize, "ShuffleDown",
                    (c, s) => c.IAdd(s.Lane, s.Index)),
                HelperFunctionName.ShuffleUp => ShuffleUp(subgroupSize),
                HelperFunctionName.ShuffleXor => ShuffleClamped(subgroupSize, "ShuffleXor",
                    (c, s) => c.BitwiseExclusiveOr(s.Lane, s.Index)),
                _ => throw new ArgumentException($"Invalid function name {name}"),
            };
        }

        // fp64 (argument 0 low word, 1 high word) to fp32, rounding to nearest even. Zero keeps its sign; overflow is not handled.
        // Kept as it was upstream: exponent 0x7ff is not special-cased, so the implicit bit carries into the sign
        // (+inf -> -0.0, -inf -> +0.0, NaN -> 0x80000000 plus payload).
        private static Function ConvertDoubleToFloat()
        {
            EmitterContext context = new();

            Operand low = Argument(0);
            Operand high = Argument(1);

            // The low word's top 10 bits and the high word's 20 mantissa bits; the low 22 bits only as a sticky bit.
            Operand lowRest = context.BitwiseAnd(low, Const((1 << 22) - 1));
            Operand mantissa = context.ShiftRightU32(low, Const(22));

            mantissa = context.BitwiseOr(mantissa, context.ShiftLeft(context.BitwiseAnd(high, Const(0xfffff)), Const(10)));
            mantissa = context.BitwiseOr(mantissa, context.ConditionalSelect(lowRest, Const(1), Const(0)));

            Operand exponent = context.BitwiseAnd(context.ShiftRightU32(high, Const(20)), Const(0x7ff));
            Operand sign = context.ShiftRightS32(high, Const(31));
            Operand signBit = context.ShiftLeft(sign, Const(31));
            Operand nonZero = context.BitwiseOr(mantissa, exponent);
            Operand lblNonZero = Label();

            context.BranchIfTrue(lblNonZero, nonZero);
            context.Return(signBit);
            context.MarkLabel(lblNonZero);

            Operand finite = context.ICompareNotEqual(exponent, Const(0x7ff));

            mantissa = context.BitwiseOr(mantissa, Const(0x40000000)); // implicit one
            exponent = context.ISubtract(exponent, Const(0x381));      // rebias by 1023 - 127, and one more: the implicit one adds it back

            // Round to nearest, ties to even: add half, and clear bit 0 on an exact tie.
            Operand roundBits = context.BitwiseAnd(mantissa, Const(0x7f));
            Operand notTie = context.BitwiseExclusiveOr(roundBits, Const(0x40));

            mantissa = context.ShiftRightU32(context.IAdd(mantissa, Const(0x40)), Const(7));
            mantissa = context.BitwiseAnd(mantissa, context.ConditionalSelect(notTie, Const(~0), Const(~1)));

            exponent = context.ConditionalSelect(mantissa, exponent, Const(0));
            exponent = context.ConditionalSelect(finite, exponent, Const(0xff));

            Operand result = context.IAdd(context.IAdd(mantissa, context.ShiftLeft(exponent, Const(23))), signBit);

            context.Return(result);

            return Finish(context, "ConvertDoubleToFloat", true, 2, 0);
        }

        // fp32 (argument 0) to fp64 (out arguments 1 low word, 2 high word), Kept as it was upstream: denormals take
        // shift = 32 - FindMSB and exponent -shift, which looks wrong for them.
        private static Function ConvertFloatToDouble()
        {
            EmitterContext context = new();

            Operand value = Argument(0);

            Operand mantissa = context.BitwiseAnd(value, Const(0x7fffff));
            Operand exponent = context.BitwiseAnd(context.ShiftRightU32(value, Const(23)), Const(0xff));
            Operand sign = context.ShiftRightS32(value, Const(31));

            Operand finite = context.ICompareNotEqual(exponent, Const(0xff));
            Operand exponentNonZero = context.ICompareNotEqual(exponent, Const(0));
            Operand notDenormal = context.BitwiseOr(exponentNonZero, context.ICompareEqual(mantissa, Const(0)));

            exponent = context.IAdd(exponent, Const(0x380));

            Operand shift = context.ISubtract(Const(32), context.FindMSBU32(mantissa));
            Operand denormalExponent = context.ISubtract(context.ISubtract(Const(1), shift), Const(1));
            Operand denormalMantissa = context.ShiftLeft(mantissa, shift);

            exponent = context.ConditionalSelect(finite, exponent, Const(0x7ff));
            exponent = context.ConditionalSelect(notDenormal, exponent, denormalExponent);
            mantissa = context.ConditionalSelect(exponentNonZero, mantissa, denormalMantissa);

            Operand resultLow = context.ShiftLeft(mantissa, Const(29));
            Operand resultHigh = context.ShiftRightU32(mantissa, Const(3));

            resultHigh = context.IAdd(resultHigh, context.ShiftLeft(exponent, Const(20)));
            resultHigh = context.IAdd(resultHigh, context.ShiftLeft(sign, Const(31)));

            context.Copy(Argument(1), resultLow);
            context.Copy(Argument(2), resultHigh);
            context.Return();

            return Finish(context, "ConvertFloatToDouble", false, 1, 2);
        }

        // Arguments: word offset, value. Returns the old value.
        private static Function SharedAtomicSigned(int id, bool isMin)
        {
            EmitterContext context = new();

            Operand wordOffset = Argument(0);
            Operand value = Argument(1);

            Operand result = SharedCasLoop(context, wordOffset, id, old => isMin
                ? context.IMinimumS32(old, value)
                : context.IMaximumS32(old, value));

            context.Return(result);

            return Finish(context, $"SharedAtomic{(isMin ? "Min" : "Max")}_{id}", true, 2, 0);
        }

        // Arguments: byte offset, value (its low bitSize bits are stored).
        private static Function SharedStore(int id, int bitSize)
        {
            EmitterContext context = new();

            Operand offset = Argument(0);
            Operand value = Argument(1);

            Operand wordOffset = context.ShiftRightU32(offset, Const(2));
            Operand bitOffset = GetBitOffset(context, offset);

            SharedCasLoop(context, wordOffset, id, old => context.BitfieldInsert(old, value, bitOffset, Const(bitSize)));

            context.Return();

            return Finish(context, $"SharedStore{bitSize}_{id}", false, 2, 0);
        }

        // Loads the word, computes the new value from it, and retries the compare-and-swap until no other write came between.
        // Returns the value loaded (in the last iteration).
        private static Operand SharedCasLoop(EmitterContext context, Operand wordOffset, int id, Func<Operand, Operand> update)
        {
            Operand lblLoop = Label();

            context.MarkLabel(lblLoop);

            Operand old = context.Load(StorageKind.SharedMemory, id, wordOffset);
            Operand updated = update(old);
            Operand seen = context.AtomicCompareAndSwap(StorageKind.SharedMemory, id, wordOffset, old, updated);
            Operand failed = context.ICompareNotEqual(seen, old);

            context.BranchIfTrue(lblLoop, failed);

            return old;
        }

        // The values a shuffle's source lane is computed from (see ShuffleClamped).
        private readonly record struct ShuffleOperands(Operand Index, Operand SegMask, Operand Lane, Operand MinLane);

        // Shuffle, ShuffleDown and ShuffleXor. Arguments: value, lane operand (five bits), SHFL mask (clamp in bits 0-4, segment
        // mask in bits 8-12). Out argument 3: valid (source lane within the segment's clamp). Invalid lanes return their own value.
        private static Function ShuffleClamped(int subgroupSize, string name, Func<EmitterContext, ShuffleOperands, Operand> sourceLane)
        {
            EmitterContext context = new();

            Operand value = Argument(0);
            Operand index = context.BitwiseAnd(Argument(1), Const(31));
            Operand mask = Argument(2);

            Operand clamp = context.BitwiseAnd(mask, Const(0x1f));
            Operand segMask = context.BitwiseAnd(context.ShiftRightU32(mask, Const(8)), Const(0x1f));
            Operand lane = LoadLaneId(context, subgroupSize);
            Operand minLane = context.BitwiseAnd(lane, segMask);
            Operand maxLane = context.BitwiseOr(context.BitwiseAnd(clamp, context.BitwiseNot(segMask)), minLane);
            Operand source = sourceLane(context, new ShuffleOperands(index, segMask, lane, minLane));
            Operand valid = context.ICompareLessOrEqualUnsigned(source, maxLane);

            return FinishShuffle(context, subgroupSize, name, value, source, valid);
        }

        // ShuffleUp: as above, but the bound is a minimum (the segment start or the clamp, whichever is larger) and the
        // operations come in a different order.
        private static Function ShuffleUp(int subgroupSize)
        {
            EmitterContext context = new();

            Operand value = Argument(0);
            Operand index = context.BitwiseAnd(Argument(1), Const(31));
            Operand mask = Argument(2);

            Operand segMask = context.BitwiseAnd(context.ShiftRightU32(mask, Const(8)), Const(0x1f));
            Operand lane = LoadLaneId(context, subgroupSize);
            Operand minLane = context.BitwiseAnd(lane, segMask);
            Operand clamp = context.BitwiseAnd(mask, Const(0x1f));
            Operand bound = context.BitwiseOr(minLane, context.BitwiseAnd(clamp, context.BitwiseNot(segMask)));
            Operand source = context.ISubtract(lane, index);
            Operand valid = context.ICompareGreaterOrEqual(source, bound);

            return FinishShuffle(context, subgroupSize, "ShuffleUp", value, source, valid);
        }

        private static Function FinishShuffle(EmitterContext context, int subgroupSize, string name, Operand value, Operand source, Operand valid)
        {
            context.Copy(Argument(3), valid);

            Operand result = context.Shuffle(value, SubgroupShuffleIndex(context, SafeShuffleSource(context, source, valid, subgroupSize), subgroupSize));

            context.Return(context.ConditionalSelect(valid, result, value));

            return Finish(context, name, true, 3, 1);
        }

        private static Operand IsNativeWarp(EmitterContext context)
        {
            return context.ICompareLessOrEqualUnsigned(context.Load(StorageKind.Input, IoVariable.SubgroupSize), Const(32));
        }

        // On wider subgroups an invalid lane reads itself instead (its source may be outside the subgroup); on 32-wide ones the
        // source is used as is.
        private static Operand SafeShuffleSource(EmitterContext context, Operand source, Operand valid, int subgroupSize)
        {
            Operand safe = context.ConditionalSelect(valid, source, LoadLaneId(context, subgroupSize));

            return context.ConditionalSelect(IsNativeWarp(context), source, safe);
        }

        // The lane id within the emulated 32-lane warp (the low five bits when the subgroup may be wider).
        private static Operand LoadLaneId(EmitterContext context, int subgroupSize)
        {
            if (subgroupSize <= 32)
            {
                return context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
            }

            Operand lane = context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);

            return context.ConditionalSelect(IsNativeWarp(context), lane, context.BitwiseAnd(lane, Const(0x1f)));
        }

        // A warp lane to a subgroup lane: adds the start of the invocation's 32-lane half when the subgroup may be wider.
        private static Operand SubgroupShuffleIndex(EmitterContext context, Operand warpLane, int subgroupSize)
        {
            if (subgroupSize <= 32)
            {
                return warpLane;
            }

            Operand halfStart = context.ConditionalSelect(
                IsNativeWarp(context),
                Const(0),
                context.BitwiseAnd(context.Load(StorageKind.Input, IoVariable.SubgroupLaneId), Const(~31)));

            return context.BitwiseOr(halfStart, warpLane);
        }

        // Arguments: coordinate, texture index, and in fragment shaders whether the coordinate is Y (else X).
        private Function TexelFetchScale()
        {
            EmitterContext context = new();

            Operand input = Argument(0);
            Operand samplerIndex = Argument(1);
            Operand index = ScaleIndex(context, samplerIndex);

            Operand scale = context.Load(StorageKind.ConstantBuffer, 0, Const((int)SupportBufferField.RenderScale), index);

            ReturnInputIfScaleIsOne(context, scale, input);

            int inArgumentsCount = 2;

            // A negative scale in a fragment shader: the render target is scaled by -scale; the fetch adds the fragment's
            // offset within its scaled texel.
            if (_stage == ShaderStage.Fragment)
            {
                Operand scaleNegative = context.FPCompareLess(scale, ConstF(0f));
                Operand lblNotNegative = Label();

                context.BranchIfFalse(lblNotNegative, scaleNegative);

                Operand negScale = context.FPNegate(scale);
                Operand scaled = context.FPMultiply(context.IConvertS32ToFP32(input), negScale);
                Operand fragCoordX = context.Load(StorageKind.Input, IoVariable.FragmentCoord, null, Const(0));
                Operand fragCoordY = context.Load(StorageKind.Input, IoVariable.FragmentCoord, null, Const(1));
                Operand fragCoord = context.ConditionalSelect(Argument(2), fragCoordY, fragCoordX);
                Operand bias = context.FPModulo(fragCoord, negScale);
                Operand withBias = context.FPAdd(scaled, bias);

                context.Return(context.FP32ConvertToS32(withBias));
                context.MarkLabel(lblNotNegative);

                inArgumentsCount = 3;
            }

            Operand result = context.FPMultiply(context.IConvertS32ToFP32(input), scale);

            context.Return(context.FP32ConvertToS32(result));

            return Finish(context, "TexelFetchScale", true, inArgumentsCount, 0);
        }

        // Arguments: size, texture index.
        private Function TextureSizeUnscale()
        {
            EmitterContext context = new();

            Operand input = Argument(0);
            Operand samplerIndex = Argument(1);
            Operand index = ScaleIndex(context, samplerIndex);

            Operand scale = context.FPAbsolute(context.Load(StorageKind.ConstantBuffer, 0, Const((int)SupportBufferField.RenderScale), index));

            ReturnInputIfScaleIsOne(context, scale, input);

            Operand result = context.FPDivide(context.IConvertS32ToFP32(input), scale);

            context.Return(context.FP32ConvertToS32(result));

            return Finish(context, "TextureSizeUnscale", true, 2, 0);
        }

        private static void ReturnInputIfScaleIsOne(EmitterContext context, Operand scale, Operand input)
        {
            Operand scaleIsOne = context.FPCompareEqual(scale, ConstF(1f));
            Operand lblNotOne = Label();

            context.BranchIfFalse(lblNotOne, scaleIsOne);
            context.Return(input);
            context.MarkLabel(lblNotOne);
        }

        // The texture's entry in the support buffer's render scale array: after the one for the render target, and in vertex
        // shaders after the fragment stage's entries.
        private Operand ScaleIndex(EmitterContext context, Operand index)
        {
            if (_stage == ShaderStage.Vertex)
            {
                Operand fragScaleCount = context.Load(StorageKind.ConstantBuffer, 0, Const((int)SupportBufferField.FragmentRenderScaleCount));

                return context.IAdd(Const(1), context.IAdd(index, fragScaleCount));
            }

            return context.IAdd(Const(1), index);
        }
    }
}
