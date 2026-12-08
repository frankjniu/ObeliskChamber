// Dominators and dominance frontiers of a function's blocks, for SSA construction (Ssa.cs): each block's immediate dominator,
// by the iterative algorithm of Cooper, Harvey and Kennedy, "A Simple, Fast Dominance Algorithm"
// (https://www.cs.rice.edu/~keith/EMBED/dom.pdf), and each block's dominance frontier, by their walk from each join block's
// predecessors up to the join's immediate dominator.
//
// Derived from Ryujinx's Translation/Dominance (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.
// Same results needs the same frontier order: frontiers are hash sets that SSA construction walks in insertion order.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;

namespace Nx.Shaders.Passes
{
    static class Dominance
    {
        public static void FindDominators(ControlFlowGraph cfg)
        {
            BasicBlock entry = cfg.Blocks[0];

            entry.ImmediateDominator = entry;

            bool changed;

            do
            {
                changed = false;

                // Reverse post-order, without the entry (last in post-order).
                for (int index = cfg.PostOrderBlocks.Length - 2; index >= 0; index--)
                {
                    BasicBlock block = cfg.PostOrderBlocks[index];
                    BasicBlock idom = null;

                    // Predecessors not processed yet (no dominator so far) are skipped.
                    foreach (BasicBlock pred in block.Predecessors)
                    {
                        if (pred.ImmediateDominator == null)
                        {
                            continue;
                        }

                        idom = idom == null ? pred : CommonDominator(cfg, pred, idom);
                    }

                    if (block.ImmediateDominator != idom)
                    {
                        block.ImmediateDominator = idom;
                        changed = true;
                    }
                }
            }
            while (changed);
        }

        public static void FindDominanceFrontiers(BasicBlock[] blocks)
        {
            foreach (BasicBlock join in blocks)
            {
                if (join.Predecessors.Count < 2)
                {
                    continue;
                }

                foreach (BasicBlock pred in join.Predecessors)
                {
                    for (BasicBlock runner = pred; runner != join.ImmediateDominator; runner = runner.ImmediateDominator)
                    {
                        runner.DominanceFrontiers.Add(join);
                    }
                }
            }
        }

        // Walks both blocks up the dominator tree (the one earlier in post-order moves) until they meet.
        private static BasicBlock CommonDominator(ControlFlowGraph cfg, BasicBlock a, BasicBlock b)
        {
            int[] position = cfg.PostOrderMap;

            while (a != b)
            {
                while (position[a.Index] < position[b.Index])
                {
                    a = a.ImmediateDominator;
                }

                while (position[b.Index] < position[a.Index])
                {
                    b = b.ImmediateDominator;
                }
            }

            return a;
        }
    }
}
