// Redundant branch removal: a block ending in a branch to the same target as the unconditional branch that is all of the next
// non-empty block loses its branch edge (the optimizer then removes the branch operation), since falling through gets there too.
//
// Derived from Ryujinx's Translation/Optimizations/BranchElimination (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class BranchElimination
    {
        // True when the block's branch edge was dropped; the caller removes its last operation (the branch).
        public static bool RunPass(BasicBlock block)
        {
            if (!block.HasBranch || !JumpsWhereNextBlockJumps((Operation)block.GetLastOp(), NextNonEmpty(block)))
            {
                return false;
            }

            block.Branch = null;

            return true;
        }

        // The next block starts with an unconditional branch whose target label is this branch's.
        private static bool JumpsWhereNextBlockJumps(Operation branch, BasicBlock next)
        {
            return next?.Operations.First?.Value is Operation first && first.Inst == IrOp.Branch && branch.Dest == first.Dest;
        }

        private static BasicBlock NextNonEmpty(BasicBlock block)
        {
            for (block = block.Next; block != null && block.Operations.Count == 0; block = block.Next)
            {
                if (block.HasBranch)
                {
                    throw new InvalidOperationException("Found a bogus empty block that \"ends with a branch\".");
                }
            }

            return block;
        }
    }
}
