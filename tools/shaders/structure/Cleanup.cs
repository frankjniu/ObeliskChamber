// Our structurizer: the last pass over a function's AST. Folds a local's only definition into its uses (when it is used once, or
// is a cheap unary of an operand), drops locals nothing reads, removes empty if/else blocks and turns "else { if }" into else-if.
// Replaced Ryujinx's AstOptimizer (MIT, Copyright (c) Ryujinx Team and Contributors), including our former spirv-call-args
// change (atomics and calls are never folded or dropped; call arguments stay locals); see Structurizer.cs.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System.Collections.Generic;
using System.Linq;
using static Ryujinx.Graphics.Shader.StructuredIr.AstHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Structure
{
    static class Cleanup
    {
        public static void Run(StructuredFunction function, bool debugMode)
        {
            // Debug mode keeps every assignment, so the output follows the disassembly line by line.
            if (!debugMode)
            {
                FoldAndDropLocals(function);
            }

            RemoveEmptyBlocks(function.MainBlock);
        }

        private static void FoldAndDropLocals(StructuredFunction function)
        {
            AstBlockVisitor visitor = new(function.MainBlock);

            foreach (IAstNode node in visitor.Visit())
            {
                if (node is not AstAssignment { Destination: AstOperand local } assignment)
                {
                    continue;
                }

                // An atomic or a call keeps its assignment (it must run once), so it is never folded into a use either.
                bool sideEffects = assignment.Source is AstOperation { } op && (op.Inst.IsAtomic() || op.Inst == IrOp.Call);
                bool worthFolding = local.Uses.Count == 1 || IsCheapUnary(assignment.Source);

                if (local.Defs.Count == 1 && worthFolding && !sideEffects)
                {
                    Fold(local, assignment.Source);
                }

                if (local.Type == OperandType.LocalVariable && local.Uses.Count == 0 && !sideEffects)
                {
                    visitor.Block.Remove(assignment);
                    function.Locals.Remove(local);
                }
            }
        }

        /// <summary>A unary operation on a plain operand (or a copy): cheap enough to repeat at every use.</summary>
        private static bool IsCheapUnary(IAstNode source) =>
            source is AstOperation op && InstructionInfo.IsUnary(op.Inst) && (op.GetSource(0) is AstOperand || op.Inst == IrOp.Copy);

        private static void Fold(AstOperand local, IAstNode value)
        {
            foreach (IAstNode use in local.Uses.ToArray())
            {
                switch (use)
                {
                    case AstBlock block:
                        block.Condition = value;
                        break;

                    case AstOperation { Inst: IrOp.Call }:
                        // Call arguments stay the locals the structurizer made for them (the back end passes their pointers).
                        break;

                    case AstOperation operation:
                        for (int i = 0; i < operation.SourcesCount; i++)
                        {
                            if (operation.GetSource(i) == local)
                            {
                                operation.SetSource(i, value);
                            }
                        }

                        break;

                    case AstAssignment assignment:
                        assignment.Source = value;
                        break;
                }
            }
        }

        /// <summary>
        /// Breadth first: an empty if goes (its else, if any, becomes "if (!condition)"), an empty else goes, and an if that is
        /// alone in an else (with its own else) becomes an else-if.
        /// </summary>
        private static void RemoveEmptyBlocks(AstBlock main)
        {
            Queue<AstBlock> pending = new();
            pending.Enqueue(main);

            while (pending.TryDequeue(out AstBlock block))
            {
                foreach (IAstNode node in block)
                {
                    if (node is AstBlock child)
                    {
                        pending.Enqueue(child);
                    }
                }

                AstBlock parent = block.Parent;

                if (parent == null)
                {
                    continue;
                }

                AstBlock next = Next(block) as AstBlock;
                bool hasElse = next != null && next.Type == AstBlockType.Else;
                bool isIf = block.Type == AstBlockType.If;

                if (block.Count == 0)
                {
                    if (isIf)
                    {
                        if (hasElse)
                        {
                            next.TurnIntoIf(InverseCond(block.Condition));
                        }

                        parent.Remove(block);
                    }
                    else if (block.Type == AstBlockType.Else)
                    {
                        parent.Remove(block);
                    }
                }
                else if (isIf && parent.Type == AstBlockType.Else && parent.Count == (hasElse ? 2 : 1))
                {
                    AstBlock grandparent = parent.Parent;

                    parent.Remove(block);
                    grandparent.AddAfter(parent, block);

                    if (hasElse)
                    {
                        parent.Remove(next);
                        grandparent.AddAfter(block, next);
                    }

                    grandparent.Remove(parent);
                    block.TurnIntoElseIf();
                }
            }
        }
    }
}
