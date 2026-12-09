// The control flow graph of one function: its operations cut into basic blocks at labels and branches, each block linked to
// the block it falls through to (Next) and the block it branches to (Branch), blocks no edge reaches dropped, and a post-order
// of the blocks for the dominance and register-usage passes.
//
// Derived from Ryujinx's Translation/ControlFlowGraph (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.
// Same results needs the same block order and the same predecessor order (each Next/Branch assignment appends to the target's
// predecessor list; later passes walk those lists in order).

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class ControlFlowGraph
    {
        public BasicBlock[] Blocks { get; }

        /// <summary>Blocks reached from the entry, in depth-first post-order (fall-through edge first); the entry is last.</summary>
        public BasicBlock[] PostOrderBlocks { get; }

        /// <summary>Block index to its position in PostOrderBlocks (0 for blocks the entry doesn't reach).</summary>
        public int[] PostOrderMap { get; }

        public ControlFlowGraph(BasicBlock[] blocks)
        {
            Blocks = blocks;
            PostOrderMap = new int[blocks.Length];
            PostOrderBlocks = PostOrder(blocks, PostOrderMap);
        }

        public static ControlFlowGraph Create(Operation[] operations)
        {
            Builder builder = new();

            foreach (Operation operation in operations)
            {
                builder.Add(operation);
            }

            return new ControlFlowGraph(builder.ReachableBlocks());
        }

        // Iterative depth-first walk: a block goes back on the stack under each successor it hasn't seen yet, and is placed
        // once it has none left.
        private static BasicBlock[] PostOrder(BasicBlock[] blocks, int[] postOrderMap)
        {
            HashSet<BasicBlock> visited = [blocks[0]];
            Stack<BasicBlock> stack = new();
            List<BasicBlock> order = new(blocks.Length);

            stack.Push(blocks[0]);

            while (stack.TryPop(out BasicBlock block))
            {
                BasicBlock successor = null;

                if (block.Next != null && visited.Add(block.Next))
                {
                    successor = block.Next;
                }
                else if (block.Branch != null && visited.Add(block.Branch))
                {
                    successor = block.Branch;
                }

                if (successor != null)
                {
                    stack.Push(block);
                    stack.Push(successor);
                }
                else
                {
                    postOrderMap[block.Index] = order.Count;
                    order.Add(block);
                }
            }

            return order.ToArray();
        }

        private sealed class Builder
        {
            private readonly List<BasicBlock> _blocks = [];

            // Label operand to its block; a branch forward makes the block before its label is seen (and before it has an index).
            private readonly Dictionary<Operand, BasicBlock> _labels = new();

            private BasicBlock _current;
            private bool _startNewBlock = true;

            public void Add(Operation operation)
            {
                if (operation.Inst == IrOp.MarkLabel)
                {
                    if (_labels.TryGetValue(operation.Dest, out BasicBlock labelled))
                    {
                        labelled.Index = _blocks.Count;
                        _blocks.Add(labelled);
                        Enter(labelled);
                    }
                    else
                    {
                        _labels.Add(operation.Dest, AppendNewBlock());
                    }
                }
                else
                {
                    if (_startNewBlock)
                    {
                        AppendNewBlock();
                    }

                    _current.Operations.AddLast(operation);
                }

                _startNewBlock = operation.Inst is IrOp.Branch or IrOp.BranchIfTrue or IrOp.BranchIfFalse;

                if (_startNewBlock)
                {
                    if (!_labels.TryGetValue(operation.Dest, out BasicBlock target))
                    {
                        target = new BasicBlock();
                        _labels.Add(operation.Dest, target);
                    }

                    _current.Branch = target;
                }
            }

            // Blocks other than the entry with no predecessor are dropped (and unlinked, which can leave others with none),
            // until none is left; the rest are renumbered in order.
            public BasicBlock[] ReachableBlocks()
            {
                bool removed;

                do
                {
                    removed = false;

                    for (int index = 1; index < _blocks.Count; index++)
                    {
                        BasicBlock block = _blocks[index];

                        if (block.Predecessors.Count == 0)
                        {
                            block.Next = null;
                            block.Branch = null;
                            _blocks.RemoveAt(index--);
                            removed = true;
                        }
                        else
                        {
                            block.Index = index;
                        }
                    }
                }
                while (removed);

                return _blocks.ToArray();
            }

            private BasicBlock AppendNewBlock()
            {
                BasicBlock block = new(_blocks.Count);
                _blocks.Add(block);
                Enter(block);

                return block;
            }

            // The previous block falls through into the new one unless it ends in an unconditional jump, discard or return.
            private void Enter(BasicBlock block)
            {
                if (_current != null && !EndsUnconditionally(_current))
                {
                    _current.Next = block;
                }

                _current = block;
            }

            private static bool EndsUnconditionally(BasicBlock block)
            {
                return block.GetLastOp() is Operation last && last.Inst is IrOp.Branch or IrOp.Discard or IrOp.Return;
            }
        }
    }
}
