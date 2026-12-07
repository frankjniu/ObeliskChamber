// Global memory to storage buffers: Maxwell/Ampere shaders read and write buffers through 64-bit global addresses, which a
// Vulkan shader has no way to dereference. The driver keeps each storage buffer's descriptor (base address low and high word,
// size) in constant buffer words, usually in c[0], and the compiled code adds an offset to the base it loaded from there. This
// pass follows each global address back to the constant-buffer word it came from and turns the access into a storage buffer
// access at (address - base). When the base is not found, or the access is a small integer or an atomic the inline form can't
// express, the access calls a generated helper function instead (GlobalToStorageHelpers.cs). Bases that the code parks in
// shared or local memory before using them are tracked too.
//
// Derived from Ryujinx's Translation/Optimizations/GlobalToStorage (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results, including our former spirv-g2s-c0-base change (an address made of two constant-buffer values prefers the c[0]
// addend as the base). Same results needs the same order of every IR change and every resource and helper registration:
// the order of registration decides bindings and SPIR-V ids.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using System.Linq;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static partial class GlobalToStorage
    {
        // NVN keeps the storage buffer descriptors in this constant buffer.
        private const int DriverCbSlot = 0;

        /// <summary>
        /// Where a storage buffer's descriptor sits (constant buffer slot and word offset), and for an access, the byte offset
        /// into the buffer: <see cref="Offset"/> (an operand) plus <see cref="ConstOffset"/>. Offset is null when only the
        /// buffer is known.
        /// </summary>
        private readonly struct BufferMatch
        {
            public static BufferMatch None => new(-1, 0);

            public bool Found => CbSlot != -1;
            public int CbSlot { get; }
            public int CbOffset { get; }
            public Operand Offset { get; }
            public int ConstOffset { get; }

            public BufferMatch(int cbSlot, int cbOffset, Operand offset = null, int constOffset = 0)
            {
                CbSlot = cbSlot;
                CbOffset = cbOffset;
                Offset = offset;
                ConstOffset = constOffset;
            }
        }

        private enum SpillKind
        {
            Local,
            Shared,
        }

        /// <summary>A word of shared memory (base operand + constant) or local memory (constant only, base null).</summary>
        private readonly record struct SpillSlot(Operand BaseOffset, int ConstOffset, SpillKind Kind);

        /// <summary>
        /// Buffer bases the shader stored to shared or local memory, by the slot they were stored to: for each slot, the buffers
        /// (by packed descriptor location) a store put there, with the offset that came with it (null once two stores of the
        /// same buffer disagree).
        /// </summary>
        private sealed class SpilledBases
        {
            private readonly Dictionary<SpillSlot, Dictionary<uint, BufferMatch>> _slots = new();

            public void Add(SpillSlot slot, uint descriptor, BufferMatch match)
            {
                if (!_slots.TryGetValue(slot, out Dictionary<uint, BufferMatch> buffers))
                {
                    _slots.Add(slot, new Dictionary<uint, BufferMatch>() { { descriptor, match } });
                }
                else if (buffers.TryGetValue(descriptor, out BufferMatch existing))
                {
                    if (existing.Offset != null &&
                        (existing.Offset != match.Offset || existing.ConstOffset != match.ConstOffset))
                    {
                        buffers[descriptor] = new BufferMatch(match.CbSlot, match.CbOffset);
                    }
                }
                else
                {
                    buffers.Add(descriptor, match);
                }
            }

            /// <summary>The buffer stored to the slot, when exactly one was.</summary>
            public bool TryGet(SpillSlot slot, out BufferMatch match)
            {
                if (_slots.TryGetValue(slot, out Dictionary<uint, BufferMatch> buffers) && buffers.Count == 1)
                {
                    BufferMatch only = buffers.Values.First();

                    if (only.Found)
                    {
                        match = only;
                        return true;
                    }
                }

                match = default;
                return false;
            }
        }

        public static void RunPass(
            HelperFunctionManager hfm,
            BasicBlock[] blocks,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TargetLanguage targetLanguage)
        {
            HelperCache helpers = new(hfm);
            SpilledBases spilled = new();

            foreach (BasicBlock block in blocks)
            {
                // A deleted node has no Next, so a failed store that is deleted ends the walk of its block (as Ryujinx did).
                for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                {
                    if (node.Value is not Operation operation)
                    {
                        continue;
                    }

                    if (IsGlobalMemory(operation.StorageKind))
                    {
                        LinkedListNode<INode> rewritten = Rewrite(helpers, spilled, resourceManager, gpuAccessor, targetLanguage, block, node);

                        if (rewritten != null)
                        {
                            node = rewritten;
                            continue;
                        }

                        // No storage buffer: loads read 0 and stores do nothing.
                        gpuAccessor.Log($"Failed to reserve storage buffer for global memory operation \"{operation.Inst}\".");

                        if (operation.Dest != null)
                        {
                            operation.TurnIntoCopy(Const(0));
                        }
                        else
                        {
                            IrUtil.DeleteNode(node, operation);
                        }
                    }
                    else if (operation.Inst == IrOp.Store &&
                             operation.StorageKind is StorageKind.SharedMemory or StorageKind.LocalMemory)
                    {
                        // The compiler sometimes parks a buffer's base address in shared or local memory; remember which.
                        if (TryGetSpillSlot(operation, out SpillSlot slot))
                        {
                            Operand value = operation.GetSource(operation.SourcesCount - 1);
                            BufferMatch match = FindBuffer(spilled, block, value, needsOffset: false);

                            if (match.Found)
                            {
                                spilled.Add(slot, PackDescriptor(match.CbSlot, match.CbOffset), match);
                            }
                        }
                    }
                }
            }
        }

        private static bool IsGlobalMemory(StorageKind kind)
        {
            return kind is StorageKind.GlobalMemory or
                   StorageKind.GlobalMemoryS8 or
                   StorageKind.GlobalMemoryS16 or
                   StorageKind.GlobalMemoryU8 or
                   StorageKind.GlobalMemoryU16;
        }

        private static bool IsSmallInt(StorageKind kind)
        {
            return kind is StorageKind.GlobalMemoryS8 or
                   StorageKind.GlobalMemoryS16 or
                   StorageKind.GlobalMemoryU8 or
                   StorageKind.GlobalMemoryU16;
        }

        /// <summary>
        /// Replaces the global access at <paramref name="node"/> by a storage buffer access or a helper call. Returns the node
        /// the walk continues after, or null when no storage buffer binding could be had (nodes inserted before then stay).
        /// </summary>
        private static LinkedListNode<INode> Rewrite(
            HelperCache helpers,
            SpilledBases spilled,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TargetLanguage targetLanguage,
            BasicBlock block,
            LinkedListNode<INode> node)
        {
            Operation operation = node.Value as Operation;
            Operand address = operation.GetSource(0);
            BufferMatch match = FindBuffer(spilled, block, address, needsOffset: true);
            int functionId;

            if (!match.Found)
            {
                // Not one buffer: a helper that compares the address with every buffer its phi sources could come from.
                if (!TryGetMultiTargetHelper(helpers, resourceManager, gpuAccessor, targetLanguage, spilled, block, operation, out functionId))
                {
                    return null;
                }

                return InsertHelperCall(node, operation, null, functionId);
            }

            Operand offset = match.Offset;

            if (gpuAccessor.QueryHasUnalignedStorageBuffer())
            {
                // The host binds the buffer at the base rounded down to its alignment: offset = address - aligned base.
                Operand descriptorBase = Cbuf(match.CbSlot, match.CbOffset);
                Operand alignedBase = Local();
                Operand hostOffset = Local();

                int alignment = gpuAccessor.QueryHostStorageBufferOffsetAlignment();

                Operation align = new(IrOp.BitwiseAnd, alignedBase, descriptorBase, Const(-alignment));
                Operation subtract = new(IrOp.Subtract, hostOffset, address, alignedBase);

                node.List.AddBefore(node, align);
                node.List.AddBefore(node, subtract);

                offset = hostOffset;
            }
            else if (match.ConstOffset != 0)
            {
                Operand sum = Local();

                Operation add = new(IrOp.Add, sum, offset, Const(match.ConstOffset));

                node.List.AddBefore(node, add);

                offset = sum;
            }

            if (CanAccessInline(operation, targetLanguage))
            {
                return ReplaceWithStorageAccess(resourceManager, node, operation, offset, match);
            }

            if (!TryGetSingleTargetHelper(helpers, resourceManager, targetLanguage, operation, match, out functionId))
            {
                return null;
            }

            return InsertHelperCall(node, operation, offset, functionId);
        }

        // 32-bit accesses, except signed atomic min/max outside SPIR-V (GLSL lowers those to a CAS loop in a helper).
        private static bool CanAccessInline(Operation operation, TargetLanguage targetLanguage)
        {
            if (operation.StorageKind != StorageKind.GlobalMemory)
            {
                return false;
            }

            return (operation.Inst != IrOp.AtomicMaxS32 && operation.Inst != IrOp.AtomicMinS32) || targetLanguage == TargetLanguage.Spirv;
        }

        private static LinkedListNode<INode> ReplaceWithStorageAccess(
            ResourceManager resourceManager,
            LinkedListNode<INode> node,
            Operation operation,
            Operand offset,
            BufferMatch match)
        {
            bool writes = operation.Inst == IrOp.Store || operation.Inst.IsAtomic();

            if (!resourceManager.TryGetStorageBufferBinding(match.CbSlot, match.CbOffset, writes, out int binding))
            {
                return null;
            }

            Operand wordOffset = Local();
            Operand[] sources;

            if (operation.Inst == IrOp.AtomicCompareAndSwap)
            {
                sources =
                [
                    Const(binding),
                    Const(0),
                    wordOffset,
                    operation.GetSource(operation.SourcesCount - 2),
                    operation.GetSource(operation.SourcesCount - 1)
                ];
            }
            else if (writes)
            {
                sources = [Const(binding), Const(0), wordOffset, operation.GetSource(operation.SourcesCount - 1)];
            }
            else
            {
                sources = [Const(binding), Const(0), wordOffset];
            }

            Operation toWords = new(IrOp.ShiftRightU32, wordOffset, offset, Const(2));
            Operation access = new(operation.Inst, StorageKind.StorageBuffer, operation.Dest, sources);

            node.List.AddBefore(node, toWords);
            LinkedListNode<INode> accessNode = node.List.AddBefore(node, access);

            IrUtil.DeleteNode(node, operation);

            return accessNode;
        }

        /// <summary>
        /// Calls helper <paramref name="functionId"/> in place of the access. With an offset the arguments are the offset and
        /// the access's operands after the address (low, high); without, the full 64-bit address (two words) and the rest.
        /// A load becomes a copy of the call's result.
        /// </summary>
        private static LinkedListNode<INode> InsertHelperCall(LinkedListNode<INode> node, Operation operation, Operand offset, int functionId)
        {
            Operand[] sources = new Operand[operation.SourcesCount - 1 + (offset == null ? 2 : 1)];

            sources[0] = Const(functionId);

            if (offset != null)
            {
                sources[1] = offset;

                for (int index = 2; index < operation.SourcesCount; index++)
                {
                    sources[index] = operation.GetSource(index);
                }
            }
            else
            {
                for (int index = 0; index < operation.SourcesCount; index++)
                {
                    sources[index + 1] = operation.GetSource(index);
                }
            }

            bool returnsValue = operation.Dest != null;
            Operand result = returnsValue ? Local() : null;

            Operation call = new(IrOp.Call, result, sources);

            LinkedListNode<INode> callNode = node.List.AddBefore(node, call);

            if (returnsValue)
            {
                operation.TurnIntoCopy(result);
                return node;
            }

            IrUtil.DeleteNode(node, operation);
            return callNode;
        }

        // ---- finding the buffer an address points into ----------------------------------------------------------------------

        /// <summary>
        /// The buffer whose base <paramref name="address"/> is computed from: the address is a descriptor word itself, base +
        /// offset, or (base + offset) + constant, where base is a descriptor word or a value loaded back from where a store
        /// parked one. <paramref name="needsOffset"/>: a parked base only counts when its offset is known.
        /// </summary>
        private static BufferMatch FindBuffer(SpilledBases spilled, BasicBlock block, Operand address, bool needsOffset)
        {
            address = IrUtil.FindLastOperation(address, block);

            if (address.Type == OperandType.ConstantBuffer)
            {
                return MatchDescriptor(address, Const(0), 0);
            }

            Operation sum = address.AsgOp as Operation;

            if (sum == null || sum.Inst != IrOp.Add)
            {
                return FindSpilledBuffer(spilled, sum, 0, needsOffset);
            }

            Operand a = sum.GetSource(0);
            Operand b = sum.GetSource(1);
            int constOffset = 0;

            if ((a.Type == OperandType.LocalVariable && b.Type == OperandType.Constant) ||
                (b.Type == OperandType.LocalVariable && a.Type == OperandType.Constant))
            {
                // value + constant: the value may be the base itself, or a sum of base and offset.
                Operand value;
                Operand constant;

                if (a.Type == OperandType.LocalVariable)
                {
                    value = IrUtil.FindLastOperation(a, block);
                    constant = b;
                }
                else
                {
                    value = IrUtil.FindLastOperation(b, block);
                    constant = a;
                }

                BufferMatch direct = MatchDescriptor(value, constant, 0);

                if (direct.Found)
                {
                    return direct;
                }

                constOffset = constant.Value;
                sum = value.AsgOp as Operation;

                if (sum == null || sum.Inst != IrOp.Add)
                {
                    return FindSpilledBuffer(spilled, sum, constOffset, needsOffset);
                }

                a = sum.GetSource(0);
                b = sum.GetSource(1);
            }

            // Which addend is the base: a c[0] word over any other (NVN's descriptors are all in c[0]; an offset can come
            // from the shader's own constants, c[1]), else a constant-buffer word over a value, else the second addend
            // (the compiler encodes a constant-buffer operand second, so of two it is the later load).
            bool aIsDriverCb = a.Type == OperandType.ConstantBuffer && a.GetCbufSlot() == DriverCbSlot;
            bool bIsDriverCb = b.Type == OperandType.ConstantBuffer && b.GetCbufSlot() == DriverCbSlot;

            if (aIsDriverCb && !bIsDriverCb)
            {
                return MatchDescriptor(a, b, constOffset);
            }

            if (a.Type == OperandType.ConstantBuffer && b.Type != OperandType.ConstantBuffer)
            {
                return MatchDescriptor(a, b, constOffset);
            }

            return MatchDescriptor(b, a, constOffset);
        }

        /// <summary>The buffer of a base that <paramref name="load"/> reads back from shared or local memory, if one was parked there.</summary>
        private static BufferMatch FindSpilledBuffer(SpilledBases spilled, Operation load, int constOffset, bool needsOffset)
        {
            if (load != null &&
                TryGetSpillSlot(load, out SpillSlot slot) &&
                spilled.TryGet(slot, out BufferMatch match) &&
                (match.Offset != null || !needsOffset))
            {
                if (constOffset != 0)
                {
                    return new BufferMatch(match.CbSlot, match.CbOffset, match.Offset, match.ConstOffset + constOffset);
                }

                return match;
            }

            return BufferMatch.None;
        }

        // A descriptor is two words of address and one of size; its address must start at an even word.
        private static BufferMatch MatchDescriptor(Operand baseAddress, Operand offset, int constOffset)
        {
            if (baseAddress.Type == OperandType.ConstantBuffer)
            {
                int cbSlot = baseAddress.GetCbufSlot();
                int cbOffset = baseAddress.GetCbufOffset();

                if ((cbOffset & 1) == 0)
                {
                    return new BufferMatch(cbSlot, cbOffset, offset, constOffset);
                }
            }

            return BufferMatch.None;
        }

        /// <summary>
        /// The slot a shared or local memory load or store addresses. Shared memory: the byte offset before the shift to words
        /// (each shifted value is a new local, so they would never compare equal), less a constant addend. Local memory: only a
        /// constant offset.
        /// </summary>
        private static bool TryGetSpillSlot(Operation operation, out SpillSlot slot)
        {
            if (operation.Inst is IrOp.Load or IrOp.Store)
            {
                if (operation.StorageKind == StorageKind.SharedMemory)
                {
                    bool ok = TryGetSharedSlot(operation, out Operand baseOffset, out int constOffset);
                    slot = new SpillSlot(baseOffset, constOffset, SpillKind.Shared);
                    return ok;
                }

                if (operation.StorageKind == StorageKind.LocalMemory)
                {
                    Operand offset = operation.GetSource(1);
                    bool ok = offset.Type == OperandType.Constant;
                    slot = new SpillSlot(null, ok ? offset.Value : 0, SpillKind.Local);
                    return ok;
                }
            }

            slot = default;
            return false;
        }

        private static bool TryGetSharedSlot(Operation operation, out Operand baseOffset, out int constOffset)
        {
            baseOffset = null;
            constOffset = 0;

            if (operation.GetSource(1).AsgOp is Operation toWords &&
                toWords.Inst == IrOp.ShiftRightU32 &&
                toWords.GetSource(1).Type == OperandType.Constant &&
                toWords.GetSource(1).Value == 2)
            {
                baseOffset = toWords.GetSource(0);
            }

            if (baseOffset?.AsgOp is Operation add && add.Inst == IrOp.Add)
            {
                Operand a = add.GetSource(0);
                Operand b = add.GetSource(1);

                if (a.Type == OperandType.Constant && b.Type == OperandType.LocalVariable)
                {
                    constOffset = a.Value;
                    baseOffset = b;
                }
                else if (a.Type == OperandType.LocalVariable && b.Type == OperandType.Constant)
                {
                    baseOffset = a;
                    constOffset = b.Value;
                }
            }

            return baseOffset != null && baseOffset.Type == OperandType.LocalVariable;
        }

        // A descriptor location as one key: slot in the low 16 bits, word offset in the high 16.
        private static uint PackDescriptor(int cbSlot, int cbOffset)
        {
            return (uint)((ushort)cbSlot | ((ushort)cbOffset << 16));
        }

        private static (int cbSlot, int cbOffset) UnpackDescriptor(uint packed)
        {
            return ((ushort)packed, (ushort)(packed >> 16));
        }
    }
}
