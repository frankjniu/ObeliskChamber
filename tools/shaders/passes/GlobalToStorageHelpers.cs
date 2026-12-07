// The helper functions of the global-to-storage pass (GlobalToStorage.cs), for accesses it can't rewrite in place. Two kinds:
// - single target: the buffer is known but the access is a small integer (8/16-bit load or store on 32-bit words: shift and
//   mask, or a compare-and-swap loop for a store), or a signed atomic min/max outside SPIR-V. Arguments: offset, then the
//   access's values.
// - multi target: the buffer is not known. The helper takes the 64-bit address and checks it against each buffer the address
//   could come from (the descriptors found along its phi sources), in turn, and accesses the first whose range holds it; a
//   load that matches none reads 0, a store does nothing.
// One helper per (instruction, storage kind, single or multi, buffers), shared by all accesses that need it.
//
// Derived from Ryujinx's Translation/Optimizations/GlobalToStorage (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results (see GlobalToStorage.cs).

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Text;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static partial class GlobalToStorage
    {
        /// <summary>The helpers made so far, by what they do; new ones go to the shader's helper function list.</summary>
        private sealed class HelperCache
        {
            private readonly record struct Entry(int FunctionId, IrOp Inst, StorageKind Kind, bool IsMultiTarget, List<uint> Descriptors);

            private readonly List<Entry> _entries = [];
            private readonly HelperFunctionManager _hfm;

            public HelperCache(HelperFunctionManager hfm)
            {
                _hfm = hfm;
            }

            public int Add(Operation access, bool isMultiTarget, List<uint> descriptors, Function function)
            {
                int functionId = _hfm.AddFunction(function);

                _entries.Add(new Entry(functionId, access.Inst, access.StorageKind, isMultiTarget, descriptors));

                return functionId;
            }

            public bool TryGet(Operation access, bool isMultiTarget, List<uint> descriptors, out int functionId)
            {
                foreach (Entry entry in _entries)
                {
                    if (entry.Inst == access.Inst &&
                        entry.Kind == access.StorageKind &&
                        entry.IsMultiTarget == isMultiTarget &&
                        SameDescriptors(entry.Descriptors, descriptors))
                    {
                        functionId = entry.FunctionId;
                        return true;
                    }
                }

                functionId = -1;
                return false;
            }

            private static bool SameDescriptors(List<uint> x, List<uint> y)
            {
                if (x.Count != y.Count)
                {
                    return false;
                }

                for (int index = 0; index < x.Count; index++)
                {
                    if (x[index] != y[index])
                    {
                        return false;
                    }
                }

                return true;
            }
        }

        // The helper's in-arguments after the address (one word for single target, two for multi): CAS has compare and
        // value, other writes a value, loads none.
        private static int ValueArgumentCount(IrOp inst)
        {
            if (inst == IrOp.AtomicCompareAndSwap)
            {
                return 2;
            }

            return inst == IrOp.Store || inst.IsAtomic() ? 1 : 0;
        }

        private static bool TryGetSingleTargetHelper(
            HelperCache helpers,
            ResourceManager resourceManager,
            TargetLanguage targetLanguage,
            Operation access,
            BufferMatch match,
            out int functionId)
        {
            List<uint> descriptors = [PackDescriptor(match.CbSlot, match.CbOffset)];

            if (helpers.TryGet(access, isMultiTarget: false, descriptors, out functionId))
            {
                return true;
            }

            int argumentCount = 1 + ValueArgumentCount(access.Inst);

            EmitterContext context = new();

            Operand offset = Argument(0);
            Operand compare = null;
            Operand value = null;

            if (argumentCount == 3)
            {
                compare = Argument(1);
                value = Argument(2);
            }
            else if (argumentCount == 2)
            {
                value = Argument(1);
            }

            if (!TryEmitStorageAccess(resourceManager, targetLanguage, context, access.Inst, access.StorageKind, offset, compare, value, match, out Operand result))
            {
                functionId = 0;
                return false;
            }

            bool returnsValue = result != null;

            if (returnsValue)
            {
                context.Return(result);
            }
            else
            {
                context.Return();
            }

            string name = HelperName(access, isMultiTarget: false, descriptors);

            Function function = new(ControlFlowGraph.Create(context.GetOperations()).Blocks, name, returnsValue, argumentCount, 0);

            functionId = helpers.Add(access, isMultiTarget: false, descriptors, function);
            return true;
        }

        private static bool TryGetMultiTargetHelper(
            HelperCache helpers,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TargetLanguage targetLanguage,
            SpilledBases spilled,
            BasicBlock block,
            Operation access,
            out int functionId)
        {
            List<uint> descriptors = CollectCandidateBuffers(spilled, block, access);

            if (descriptors.Count == 0)
            {
                gpuAccessor.Log($"Failed to find storage buffer for global memory operation \"{access.Inst}\".");
            }

            if (helpers.TryGet(access, isMultiTarget: true, descriptors, out functionId))
            {
                return true;
            }

            int argumentCount = 2 + ValueArgumentCount(access.Inst);

            EmitterContext context = new();

            Operand addressLow = Argument(0);
            Operand addressHigh = Argument(1);

            foreach (uint descriptor in descriptors)
            {
                (int cbSlot, int cbOffset) = UnpackDescriptor(descriptor);

                Operand baseLow = Cbuf(cbSlot, cbOffset);
                Operand baseHigh = Cbuf(cbSlot, cbOffset + 1);
                Operand size = Cbuf(cbSlot, cbOffset + 2);

                // In range: (low - baseLow) < size, and the high word less the borrow of that subtraction is baseHigh (the
                // borrow is a comparison result, -1 when true, so it is added).
                Operand offset = context.ISubtract(addressLow, baseLow);
                Operand borrow = context.ICompareLessUnsigned(addressLow, baseLow);
                Operand lowInRange = context.ICompareLessUnsigned(offset, size);
                Operand highLessBorrow = context.IAdd(addressHigh, borrow);
                Operand highMatches = context.ICompareEqual(highLessBorrow, baseHigh);
                Operand inRange = context.BitwiseAnd(lowInRange, highMatches);

                Operand skip = Label();
                context.BranchIfFalse(skip, inRange);

                Operand compare = null;
                Operand value = null;

                if (argumentCount == 4)
                {
                    compare = Argument(2);
                    value = Argument(3);
                }
                else if (argumentCount == 3)
                {
                    value = Argument(2);
                }

                BufferMatch match = new(cbSlot, cbOffset);

                // The access uses the offset from the base rounded down to the host's alignment (where the host binds it).
                int alignment = gpuAccessor.QueryHostStorageBufferOffsetAlignment();

                Operand alignedBase = context.BitwiseAnd(baseLow, Const(-alignment));
                Operand hostOffset = context.ISubtract(addressLow, alignedBase);

                if (!TryEmitStorageAccess(resourceManager, targetLanguage, context, access.Inst, access.StorageKind, hostOffset, compare, value, match, out Operand result))
                {
                    functionId = 0;
                    return false;
                }

                if (result != null)
                {
                    context.Return(result);
                }
                else
                {
                    context.Return();
                }

                context.MarkLabel(skip);
            }

            bool returnsValue = access.Dest != null;

            if (returnsValue)
            {
                context.Return(Const(0));
            }
            else
            {
                context.Return();
            }

            string name = HelperName(access, isMultiTarget: true, descriptors);

            Function function = new(ControlFlowGraph.Create(context.GetOperations()).Blocks, name, returnsValue, argumentCount, 0);

            functionId = helpers.Add(access, isMultiTarget: true, descriptors, function);
            return true;
        }

        /// <summary>
        /// The buffers an address whose base was not found may point into, sorted by packed descriptor location: those found
        /// along the sources of the phi the address (less one constant addend) is, through nested phis breadth first; without
        /// such a phi, the one buffer found when the offset need not be known.
        /// </summary>
        private static List<uint> CollectCandidateBuffers(SpilledBases spilled, BasicBlock block, Operation access)
        {
            Queue<PhiNode> pending = new();
            HashSet<PhiNode> visited = [];
            List<uint> descriptors = [];

            Operand address = access.GetSource(0);

            if (address.AsgOp is Operation add && add.Inst == IrOp.Add)
            {
                Operand a = add.GetSource(0);
                Operand b = add.GetSource(1);

                if (a.Type == OperandType.Constant && b.Type == OperandType.LocalVariable)
                {
                    address = b;
                }
                else if (a.Type == OperandType.LocalVariable && b.Type == OperandType.Constant)
                {
                    address = a;
                }
            }

            if (address.AsgOp is PhiNode phi && visited.Add(phi))
            {
                pending.Enqueue(phi);
            }
            else
            {
                BufferMatch match = FindBuffer(spilled, block, access.GetSource(0), needsOffset: false);

                if (match.Found)
                {
                    descriptors.Add(PackDescriptor(match.CbSlot, match.CbOffset));
                }
            }

            while (pending.TryDequeue(out phi))
            {
                for (int index = 0; index < phi.SourcesCount; index++)
                {
                    BasicBlock sourceBlock = phi.GetBlock(index);
                    Operand source = phi.GetSource(index);

                    BufferMatch match = FindBuffer(spilled, sourceBlock, source, needsOffset: false);

                    if (match.Found)
                    {
                        uint descriptor = PackDescriptor(match.CbSlot, match.CbOffset);

                        if (!descriptors.Contains(descriptor))
                        {
                            descriptors.Add(descriptor);
                        }
                    }
                    else if (source.AsgOp is PhiNode nested && visited.Add(nested))
                    {
                        pending.Enqueue(nested);
                    }
                }
            }

            descriptors.Sort();

            return descriptors;
        }

        // e.g. "LoadU8_c0o4", "StoreMulti_c0o4_c0o8".
        private static string HelperName(Operation access, bool isMultiTarget, List<uint> descriptors)
        {
            StringBuilder name = new();
            name.Append(access.Inst.ToString());

            name.Append(access.StorageKind switch
            {
                StorageKind.GlobalMemoryS8 => "S8",
                StorageKind.GlobalMemoryS16 => "S16",
                StorageKind.GlobalMemoryU8 => "U8",
                StorageKind.GlobalMemoryU16 => "U16",
                _ => string.Empty,
            });

            if (isMultiTarget)
            {
                name.Append("Multi");
            }

            foreach (uint descriptor in descriptors)
            {
                (int cbSlot, int cbOffset) = UnpackDescriptor(descriptor);

                name.Append($"_c{cbSlot}o{cbOffset}");
            }

            return name.ToString();
        }

        /// <summary>
        /// Emits the storage buffer access at byte <paramref name="offset"/> into the helper body. Small integers are a shift and
        /// mask of the 32-bit word on load and a compare-and-swap loop on store; small-integer atomics are not implemented
        /// (throws). <paramref name="result"/> is the loaded or old value, null for a store. False when the buffer gets no
        /// binding.
        /// </summary>
        private static bool TryEmitStorageAccess(
            ResourceManager resourceManager,
            TargetLanguage targetLanguage,
            EmitterContext context,
            IrOp inst,
            StorageKind kind,
            Operand offset,
            Operand compare,
            Operand value,
            BufferMatch match,
            out Operand result)
        {
            result = null;
            bool writes = inst.IsAtomic() || inst == IrOp.Store;

            if (!resourceManager.TryGetStorageBufferBinding(match.CbSlot, match.CbOffset, writes, out int binding))
            {
                return false;
            }

            Operand wordOffset = context.ShiftRightU32(offset, Const(2));

            if (inst.IsAtomic())
            {
                if (IsSmallInt(kind))
                {
                    throw new NotImplementedException();
                }

                result = EmitAtomic(context, targetLanguage, inst, binding, wordOffset, compare, value);
            }
            else if (inst == IrOp.Store)
            {
                int bitSize = kind switch
                {
                    StorageKind.GlobalMemoryS8 or StorageKind.GlobalMemoryU8 => 8,
                    StorageKind.GlobalMemoryS16 or StorageKind.GlobalMemoryU16 => 16,
                    _ => 32,
                };

                if (bitSize < 32)
                {
                    Operand bitOffset = HelperFunctionManager.GetBitOffset(context, offset);

                    EmitCasLoop(context, wordOffset, binding, word => context.BitfieldInsert(word, value, bitOffset, Const(bitSize)));
                }
                else
                {
                    context.Store(StorageKind.StorageBuffer, binding, Const(0), wordOffset, value);
                }
            }
            else
            {
                result = context.Load(StorageKind.StorageBuffer, binding, Const(0), wordOffset);

                if (IsSmallInt(kind))
                {
                    Operand bitOffset = HelperFunctionManager.GetBitOffset(context, offset);

                    switch (kind)
                    {
                        case StorageKind.GlobalMemoryS8:
                            result = context.ShiftRightS32(result, bitOffset);
                            result = context.BitfieldExtractS32(result, Const(0), Const(8));
                            break;
                        case StorageKind.GlobalMemoryS16:
                            result = context.ShiftRightS32(result, bitOffset);
                            result = context.BitfieldExtractS32(result, Const(0), Const(16));
                            break;
                        case StorageKind.GlobalMemoryU8:
                            result = context.ShiftRightU32(result, bitOffset);
                            result = context.BitwiseAnd(result, Const(byte.MaxValue));
                            break;
                        case StorageKind.GlobalMemoryU16:
                            result = context.ShiftRightU32(result, bitOffset);
                            result = context.BitwiseAnd(result, Const(ushort.MaxValue));
                            break;
                    }
                }
            }

            return true;
        }

        // The atomic on the storage buffer word; signed min/max outside SPIR-V as a compare-and-swap loop. Null for an atomic
        // instruction not listed.
        private static Operand EmitAtomic(
            EmitterContext context,
            TargetLanguage targetLanguage,
            IrOp inst,
            int binding,
            Operand wordOffset,
            Operand compare,
            Operand value)
        {
            const StorageKind Sb = StorageKind.StorageBuffer;

            switch (inst)
            {
                case IrOp.AtomicAdd:
                    return context.AtomicAdd(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicAnd:
                    return context.AtomicAnd(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicCompareAndSwap:
                    return context.AtomicCompareAndSwap(Sb, binding, Const(0), wordOffset, compare, value);
                case IrOp.AtomicMaxS32:
                    return targetLanguage == TargetLanguage.Spirv
                        ? context.AtomicMaxS32(Sb, binding, Const(0), wordOffset, value)
                        : EmitCasLoop(context, wordOffset, binding, word => context.IMaximumS32(word, value));
                case IrOp.AtomicMaxU32:
                    return context.AtomicMaxU32(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicMinS32:
                    return targetLanguage == TargetLanguage.Spirv
                        ? context.AtomicMinS32(Sb, binding, Const(0), wordOffset, value)
                        : EmitCasLoop(context, wordOffset, binding, word => context.IMinimumS32(word, value));
                case IrOp.AtomicMinU32:
                    return context.AtomicMinU32(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicOr:
                    return context.AtomicOr(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicSwap:
                    return context.AtomicSwap(Sb, binding, Const(0), wordOffset, value);
                case IrOp.AtomicXor:
                    return context.AtomicXor(Sb, binding, Const(0), wordOffset, value);
                default:
                    return null;
            }
        }

        /// <summary>
        /// loop: old = word; if (CAS(word, old, update(old)) != old) goto loop. Returns old (the value before the update).
        /// </summary>
        private static Operand EmitCasLoop(EmitterContext context, Operand wordOffset, int binding, Func<Operand, Operand> update)
        {
            Operand loop = Label();

            context.MarkLabel(loop);

            Operand old = context.Load(StorageKind.StorageBuffer, binding, Const(0), wordOffset);
            Operand updated = update(old);

            Operand seen = context.AtomicCompareAndSwap(StorageKind.StorageBuffer, binding, Const(0), wordOffset, old, updated);
            Operand changed = context.ICompareNotEqual(seen, old);

            context.BranchIfTrue(loop, changed);

            return old;
        }
    }
}
