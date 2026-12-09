// SSA construction: renames the registers a function's operations read and write (GPRs, predicates, flags) to SSA locals.
// Two passes over the blocks in order:
// 1. Within each block, every register write gets a new local and later reads in the block use it. The block's last local for
//    each register is its outgoing definition, and the register is marked as needing a phi in the iterated dominance frontier
//    of the block (marked only; the phi is made when a read needs it).
// 2. Reads still naming a register (read before any write in their block) take the definition that reaches the block: a phi
//    marked in the block itself, else the nearest definition or marked phi up the dominator tree, else undefined. A phi is made
//    the first time it is needed, and its sources are found the same way from each predecessor.
//
// Derived from Ryujinx's Translation/Ssa (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results. Same results
// needs the same order of every IR change (locals and phis made, sources set): locals' use lists are hash sets whose order
// follows insertion, and later passes walk them. Kept as it was: a read in a block with a marked phi makes a new phi even when
// one for that register was already made there (from a successor's lookup); the block's definition stays the first one.

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Nx.Shaders.Passes
{
    static class Ssa
    {
        private const int GprsAndPredsCount = RegisterConsts.GprsCount + RegisterConsts.PredsCount;

        /// <summary>One block's outgoing definitions (register to its last local) and the registers it needs a phi for.</summary>
        private sealed class BlockDefs
        {
            private readonly Dictionary<Register, Operand> _defs = new();
            private readonly long[] _phiMarks = new long[(RegisterConsts.TotalCount + 63) / 64];

            public bool TryAddDef(Register reg, Operand local) => _defs.TryAdd(reg, local);

            public bool TryGetDef(Register reg, out Operand local) => _defs.TryGetValue(reg, out local);

            /// <summary>Marks the register as needing a phi here; false if it already was.</summary>
            public bool MarkPhi(Register reg)
            {
                int key = KeyOf(reg);
                long bit = 1L << (key & 63);

                if ((_phiMarks[key / 64] & bit) != 0)
                {
                    return false;
                }

                _phiMarks[key / 64] |= bit;

                return true;
            }

            public bool HasPhi(Register reg)
            {
                int key = KeyOf(reg);

                return (_phiMarks[key / 64] & (1L << (key & 63))) != 0;
            }
        }

        /// <summary>Register key to operand for the block being renamed, remembering the order keys were first set in.</summary>
        private sealed class BlockLocals
        {
            private readonly Operand[] _values = new Operand[RegisterConsts.TotalCount];
            private readonly int[] _keysInOrder = new int[RegisterConsts.TotalCount];

            public int Count { get; private set; }

            public Operand this[int key] => _values[key];

            public void Set(int key, Operand value)
            {
                if (_values[key] == null)
                {
                    _keysInOrder[Count++] = key;
                }

                _values[key] = value;
            }

            public int KeyAt(int index) => _keysInOrder[index];

            public void Clear()
            {
                for (int i = 0; i < Count; i++)
                {
                    _values[_keysInOrder[i]] = null;
                }

                Count = 0;
            }
        }

        public static void Rename(BasicBlock[] blocks)
        {
            BlockDefs[] defs = new BlockDefs[blocks.Length];

            for (int i = 0; i < blocks.Length; i++)
            {
                defs[i] = new BlockDefs();
            }

            BlockLocals locals = new();

            foreach (BasicBlock block in blocks)
            {
                RenameWithinBlock(block, locals);
                PublishDefs(block, locals, defs);
                locals.Clear();
            }

            for (int i = 0; i < blocks.Length; i++)
            {
                RenameIncoming(blocks[i], locals, defs);

                // (The last block's cache is left as it is; nothing reads it.)
                if (i < blocks.Length - 1)
                {
                    locals.Clear();
                }
            }
        }

        // Pass 1 for one block: reads of a register written earlier in the block take that write's local; every register write
        // gets a new local. Every source is set again, changed or not, as the use lists' order depends on it.
        private static void RenameWithinBlock(BasicBlock block, BlockLocals locals)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is not Operation operation)
                {
                    continue;
                }

                for (int index = 0; index < operation.SourcesCount; index++)
                {
                    Operand source = operation.GetSource(index);

                    if (source != null && source.Type == OperandType.Register)
                    {
                        source = locals[KeyOf(source.GetRegister())] ?? source;
                    }

                    operation.SetSource(index, source);
                }

                for (int index = 0; index < operation.DestsCount; index++)
                {
                    Operand dest = operation.GetDest(index);

                    if (dest != null && dest.Type == OperandType.Register)
                    {
                        Operand local = Local();

                        locals.Set(KeyOf(dest.GetRegister()), local);
                        operation.SetDest(index, local);
                    }
                }
            }
        }

        // Pass 1, end of a block: its last local per register (in first-write order) becomes its outgoing definition, and the
        // register is marked for a phi in every block of the iterated dominance frontier.
        private static void PublishDefs(BasicBlock block, BlockLocals locals, BlockDefs[] defs)
        {
            Queue<BasicBlock> work = new();

            for (int i = 0; i < locals.Count; i++)
            {
                int key = locals.KeyAt(i);
                Register reg = RegisterOf(key);

                defs[block.Index].TryAddDef(reg, locals[key]);

                work.Enqueue(block);

                while (work.TryDequeue(out BasicBlock current))
                {
                    foreach (BasicBlock frontier in current.DominanceFrontiers)
                    {
                        if (defs[frontier.Index].MarkPhi(reg))
                        {
                            work.Enqueue(frontier);
                        }
                    }
                }
            }
        }

        // Pass 2 for one block: register reads left by pass 1 take the definition reaching the block, looked up once per
        // register and then reused for the rest of the block.
        private static void RenameIncoming(BasicBlock block, BlockLocals incoming, BlockDefs[] defs)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is not Operation operation)
                {
                    continue;
                }

                for (int index = 0; index < operation.SourcesCount; index++)
                {
                    Operand source = operation.GetSource(index);

                    if (source != null && source.Type == OperandType.Register)
                    {
                        int key = KeyOf(source.GetRegister());
                        Operand known = incoming[key];

                        if (known != null)
                        {
                            source = known;
                        }
                        else
                        {
                            source = ReachingDefinition(defs, block, source.GetRegister());
                            incoming.Set(key, source);
                        }
                    }

                    operation.SetSource(index, source);
                }
            }
        }

        // The definition of a register at the start of a block: its own marked phi, else what reaches its immediate dominator.
        private static Operand ReachingDefinition(BlockDefs[] defs, BasicBlock block, Register reg)
        {
            if (defs[block.Index].HasPhi(reg))
            {
                return MakePhi(defs, block, reg);
            }

            if (block != block.ImmediateDominator)
            {
                return OutgoingDefinition(defs, block.ImmediateDominator, reg).Local;
            }

            return Undef();
        }

        // The definition of a register leaving a block: the nearest block up the dominator tree (the block itself first) that
        // defines it or has a phi marked for it (made now if needed). Undefined, attributed to the block, when none does.
        private static (BasicBlock Block, Operand Local) OutgoingDefinition(BlockDefs[] defs, BasicBlock block, Register reg)
        {
            BasicBlock current = block;

            while (true)
            {
                BlockDefs blockDefs = defs[current.Index];

                if (blockDefs.TryGetDef(reg, out Operand local))
                {
                    return (current, local);
                }

                if (blockDefs.HasPhi(reg))
                {
                    return (current, MakePhi(defs, current, reg));
                }

                if (current == current.ImmediateDominator)
                {
                    return (block, Undef());
                }

                current = current.ImmediateDominator;
            }
        }

        // Makes the phi for a register at the top of a block (after the phis already there). It becomes the block's definition
        // before its sources are looked up, so loops back to the block find it.
        private static Operand MakePhi(BlockDefs[] defs, BasicBlock block, Register reg)
        {
            Operand local = Local();
            PhiNode phi = new(local);

            InsertAfterPhis(block, phi);

            defs[block.Index].TryAddDef(reg, local);

            foreach (BasicBlock pred in block.Predecessors)
            {
                (BasicBlock defBlock, Operand value) = OutgoingDefinition(defs, pred, reg);

                phi.AddSource(defBlock, value);
            }

            return local;
        }

        // After the last of the phis that open the block (the first node is not checked: a block whose second node is a phi
        // gets it after the run of phis that starts there).
        private static void InsertAfterPhis(BasicBlock block, PhiNode phi)
        {
            LinkedListNode<INode> node = block.Operations.First;

            if (node == null)
            {
                block.Operations.AddFirst(phi);
                return;
            }

            while (node.Next?.Value is PhiNode)
            {
                node = node.Next;
            }

            if (node.Value is PhiNode)
            {
                block.Operations.AddAfter(node, phi);
            }
            else
            {
                block.Operations.AddFirst(phi);
            }
        }

        private static int KeyOf(Register reg)
        {
            return reg.Type switch
            {
                RegisterType.Gpr => reg.Index,
                RegisterType.Predicate => RegisterConsts.GprsCount + reg.Index,
                _ => GprsAndPredsCount + reg.Index, // flags (and the Ampere uniform registers kept as flags)
            };
        }

        private static Register RegisterOf(int key)
        {
            if (key < RegisterConsts.GprsCount)
            {
                return new Register(key, RegisterType.Gpr);
            }

            if (key < GprsAndPredsCount)
            {
                return new Register(key - RegisterConsts.GprsCount, RegisterType.Predicate);
            }

            return new Register(key - GprsAndPredsCount, RegisterType.Flag);
        }
    }
}
