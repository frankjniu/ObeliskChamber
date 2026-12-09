// Our structurizer: removes the gotos Builder left, last first, by the method of Erosa and Hendren, "Taming Control Flow: A
// Structured Approach to Eliminating Goto Statements" (ICCL 1994): move each goto outward (with loop breaks and guarding ifs) or
// inward (widening if conditions) until it is a sibling of its target label, then replace it with an if around the skipped
// statements (forward) or a do-while (backward). Replaced Ryujinx's GotoElimination (MIT, Copyright (c) Ryujinx Team and
// Contributors), which follows the same paper with its own changes for else blocks; this keeps those so the AST is unchanged.

using Ryujinx.Graphics.Shader.StructuredIr;
using System;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.StructuredIr.AstHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Structure
{
    static class GotoElimination
    {
        public static void Run(IReadOnlyList<Goto> gotos)
        {
            for (int i = gotos.Count - 1; i >= 0; i--)
            {
                Goto g = gotos[i];

                AstBlock gotoBlock = BlockOf(g.Branch);
                AstBlock labelBlock = BlockOf(g.Target);
                int gotoLevel = Depth(gotoBlock);
                int labelLevel = Depth(labelBlock);

                // Not on one ancestor line: move out to the first ancestor that is on the label's line.
                if (IndirectlyRelated(gotoBlock, labelBlock, gotoLevel, labelLevel))
                {
                    AstBlock ancestor = gotoBlock;
                    int ancestorLevel = gotoLevel;

                    do
                    {
                        ancestor = ancestor.Parent;
                        ancestorLevel--;
                    }
                    while (!DirectlyRelated(ancestor, labelBlock, ancestorLevel, labelLevel));

                    MoveOutward(g, gotoLevel, ancestorLevel);

                    gotoBlock = ancestor;
                    gotoLevel = ancestorLevel;

                    // Moving out may have put the label inside a new else block: then the label can now be before the goto.
                    if (Previous(g.Branch) is AstBlock { Type: AstBlockType.Else } elseBlock)
                    {
                        labelBlock = BlockOf(g.Target);
                        labelLevel = Depth(labelBlock);

                        if (!IndirectlyRelated(elseBlock, labelBlock, gotoLevel + 1, labelLevel))
                        {
                            g.Backwards = true;
                        }
                    }
                }

                if (DirectlyRelated(gotoBlock, labelBlock, gotoLevel, labelLevel))
                {
                    if (gotoLevel > labelLevel)
                    {
                        MoveOutward(g, gotoLevel, labelLevel);
                    }
                    else
                    {
                        if (g.Backwards)
                        {
                            Lift(g);
                        }

                        MoveInward(g);
                    }
                }

                // Siblings now.
                gotoBlock = BlockOf(g.Branch);

                if (g.Backwards)
                {
                    EncloseDoWhile(g, gotoBlock, g.Target);
                }
                else
                {
                    Enclose(gotoBlock, AstBlockType.If, g.Flag, Next(g.Branch), g.Target);
                }

                gotoBlock.Remove(g.Branch);
            }
        }

        private static bool IndirectlyRelated(AstBlock a, AstBlock b, int aLevel, int bLevel) =>
            !(a == b || DirectlyRelated(a, b, aLevel, bLevel));

        /// <summary>One block is a proper ancestor of the other.</summary>
        private static bool DirectlyRelated(AstBlock a, AstBlock b, int aLevel, int bLevel)
        {
            if (aLevel == bLevel)
            {
                return false;
            }

            (AstNode deep, int deepLevel, AstNode shallow, int shallowLevel) = aLevel > bLevel ? (a, aLevel, b, bLevel) : (b, bLevel, a, aLevel);

            while (deepLevel >= shallowLevel)
            {
                if (deep == shallow)
                {
                    return true;
                }

                deep = deep.Parent;
                deepLevel--;
            }

            return false;
        }

        /// <summary>A backward goto that must move inward: first wrap goto..label-path in a do-while, the goto as its first statement.</summary>
        private static void Lift(Goto g)
        {
            AstBlock block = BlockOf(g.Branch);
            AstBlock[] path = PathUp(block, BlockOf(g.Target));
            AstBlock first = path[^1];

            if (first.Type == AstBlockType.Else)
            {
                first = Previous(first) as AstBlock;

                if (first == null || first.Type != AstBlockType.If)
                {
                    throw new InvalidOperationException("Found an else without a matching if.");
                }
            }

            AstBlock loop = EncloseDoWhile(g, block, first);

            block.Remove(g.Branch);
            loop.AddFirst(g.Branch);

            g.Backwards = false;
        }

        private static void MoveOutward(Goto g, int gotoLevel, int targetLevel)
        {
            AstBlock origin = BlockOf(g.Branch);
            AstBlock block = origin;

            // Leaving a loop on the way out needs a break right after the goto.
            AstBlock loopBlock = origin;
            int loopLevel = gotoLevel;

            while (loopLevel > targetLevel)
            {
                AstBlock child = loopBlock;

                loopBlock = loopBlock.Parent;
                loopLevel--;

                if (child.Type == AstBlockType.DoWhile)
                {
                    EncloseSingle(g, IrOp.LoopBreak);

                    block.Remove(g.Branch);
                    loopBlock.AddAfter(child, g.Branch);

                    block = loopBlock;
                    gotoLevel = loopLevel;
                }
            }

            // Guard what follows the goto in each level it leaves.
            bool tryElse = g.Unconditional && origin.Type == AstBlockType.If;

            while (gotoLevel > targetLevel)
            {
                Enclose(block, AstBlockType.If, g.Flag, Next(g.Branch));

                block.Remove(g.Branch);

                // The goto can't go between an if and its else: it goes after the else.
                AstBlock child = block;

                if (Next(child) is AstBlock { Type: AstBlockType.Else } elseBlock)
                {
                    child = elseBlock;
                }

                block = block.Parent;
                block.AddAfter(child, g.Branch);
                gotoLevel--;

                // An unconditional goto out of an if makes what follows the if its else.
                if (tryElse && child == origin)
                {
                    IAstNode last = block == BlockOf(g.Target) && !g.Backwards ? g.Target : null;
                    AstBlock newElse = Enclose(block, AstBlockType.Else, null, Next(g.Branch), last);

                    if (newElse != null)
                    {
                        block.Remove(g.Branch);
                        block.AddAfter(newElse, g.Branch);
                    }
                }
            }
        }

        private static void MoveInward(Goto g)
        {
            AstBlock block = BlockOf(g.Branch);
            AstBlock[] path = PathUp(block, BlockOf(g.Target));

            for (int i = path.Length - 1; i >= 0; i--)
            {
                AstBlock child = path[i];
                AstBlock last = child;

                if (child.Type == AstBlockType.If)
                {
                    // Let the goto enter the if.
                    if (!HasCombined(child.Condition, IrOp.LogicalOr, g.Flag))
                    {
                        child.OrCondition(g.Flag);
                    }
                }
                else if (child.Type == AstBlockType.Else)
                {
                    // Make the matching if fail when the goto is taken, so the else is entered.
                    if (Previous(child) is not AstBlock { Type: AstBlockType.If } ifBlock)
                    {
                        throw new InvalidOperationException("Found an else without a matching if.");
                    }

                    IAstNode notTaken = InverseCond(g.Flag);

                    if (!HasCombined(ifBlock.Condition, IrOp.LogicalAnd, notTaken))
                    {
                        ifBlock.AndCondition(notTaken);
                    }

                    last = ifBlock;
                }

                Enclose(block, AstBlockType.If, g.Flag, Next(g.Branch), last);

                block.Remove(g.Branch);
                child.AddFirst(g.Branch);

                block = child;
            }
        }

        /// <summary>Whether a left-leaning chain of <paramref name="inst"/> already combines <paramref name="condition"/> in.</summary>
        private static bool HasCombined(IAstNode node, IrOp inst, IAstNode condition)
        {
            while (node is AstOperation { SourcesCount: 2 } operation)
            {
                if (operation.Inst == inst && SameCondition(operation.GetSource(1), condition))
                {
                    return true;
                }

                node = operation.GetSource(0);
            }

            return false;
        }

        private static AstBlock EncloseDoWhile(Goto g, AstBlock block, IAstNode first)
        {
            if (block.Type == AstBlockType.DoWhile && first == block.First)
            {
                // Already the loop: continue from the goto unless it is the last statement with the loop's own condition.
                if (Next(g.Branch) != null || block.Condition != g.Flag)
                {
                    EncloseSingle(g, IrOp.LoopContinue);
                }

                if (!HasCombined(block.Condition, IrOp.LogicalOr, g.Flag))
                {
                    block.OrCondition(g.Flag);
                }

                return block;
            }

            return Enclose(block, AstBlockType.DoWhile, g.Flag, first, g.Branch);
        }

        /// <summary>"if (flag) inst;" right after the goto.</summary>
        private static void EncloseSingle(Goto g, IrOp inst)
        {
            AstBlock guard = new(AstBlockType.If, g.Flag);

            BlockOf(g.Branch).AddAfter(g.Branch, guard);
            guard.AddFirst(new AstOperation(inst));
        }

        /// <summary>
        /// Moves first..last (exclusive) of <paramref name="block"/> into a new block of <paramref name="type"/>. An if is entered
        /// when the condition does NOT hold. A single node that already is such a block is reused; nothing to enclose returns null.
        /// </summary>
        private static AstBlock Enclose(AstBlock block, AstBlockType type, IAstNode condition, IAstNode first, IAstNode last = null)
        {
            if (first == last)
            {
                return null;
            }

            if (type == AstBlockType.If)
            {
                condition = InverseCond(condition);
            }

            if (Next(first) == last && first is AstBlock existing && existing.Type == type && SameCondition(existing.Condition, condition))
            {
                return existing;
            }

            AstBlock enclosing = new(type, condition);
            block.AddBefore(first, enclosing);

            while (first != last)
            {
                IAstNode next = Next(first);

                block.Remove(first);
                enclosing.Add(first);

                first = next;
            }

            return enclosing;
        }

        /// <summary>Same condition object, or "not" of the same object.</summary>
        private static bool SameCondition(IAstNode a, IAstNode b)
        {
            if (a is AstOperation { Inst: IrOp.LogicalNot } notA)
            {
                if (b is not AstOperation notB || notB.Inst != notA.Inst)
                {
                    return false;
                }

                a = notA.GetSource(0);
                b = notB.GetSource(0);
            }

            return a == b;
        }

        /// <summary>The block holding a node (for a block: its parent).</summary>
        private static AstBlock BlockOf(IAstNode node)
        {
            if (node is AstBlock block)
            {
                return block.Parent;
            }

            while (node is not AstBlock)
            {
                node = node.Parent;
            }

            return (AstBlock)node;
        }

        /// <summary>The blocks from <paramref name="bottom"/> up to, not including, <paramref name="top"/>.</summary>
        private static AstBlock[] PathUp(AstBlock top, AstBlock bottom)
        {
            List<AstBlock> path = new();

            for (AstBlock block = bottom; block != top; block = block.Parent)
            {
                path.Add(block);
            }

            return path.ToArray();
        }

        private static int Depth(AstNode node)
        {
            int depth = 0;

            for (; node != null; node = node.Parent)
            {
                depth++;
            }

            return depth;
        }
    }
}
