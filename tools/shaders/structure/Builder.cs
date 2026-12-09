// Our structurizer: builds one function's AST while the basic blocks are visited in order. A branch forward to a block inside the
// current construct opens an if; a block that a later block inside the current construct branches back to opens a do-while;
// any other branch becomes a goto: a bool "goto flag" set where the branch was and reset where it lands, removed later by
// GotoElimination. Replaced Ryujinx's StructuredProgramContext (MIT, Copyright (c) Ryujinx Team and Contributors); see
// Structurizer.cs for what must stay as it was.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using System.Linq;
using System.Numerics;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Structure
{
    /// <summary>A goto left in the AST: the branch node, and the flag assignment that resets the flag at the target.</summary>
    sealed class Goto(AstOperation branch, AstAssignment target, bool backwards)
    {
        public AstOperation Branch { get; } = branch;

        /// <summary>"flag = false" at the branch target; the label the goto jumps to.</summary>
        public AstAssignment Target { get; } = target;

        /// <summary>The flag (true when the goto is taken).</summary>
        public IAstNode Flag => Target.Destination;

        /// <summary>The target is at or before the goto, so getting there needs a loop.</summary>
        public bool Backwards { get; set; } = backwards;

        public bool Unconditional => Branch.Inst == IrOp.Branch;
    }

    sealed class Builder
    {
        public StructuredProgramInfo Info { get; } = new();
        public ShaderDefinitions Definitions { get; }
        public ResourceManager Resources { get; }
        public StructuredFunction Function { get; private set; }

        // The construct being filled and the block index where it ends (and where the innermost loop ends); enclosing ones stacked.
        private AstBlock _block;
        private int _end;
        private int _loopEnd;
        private Stack<(AstBlock Block, int End, int LoopEnd)> _outer;

        private HashSet<BasicBlock> _loopTails;            // blocks whose back branch became a do-while condition
        private Dictionary<Operand, AstOperand> _locals;   // IR locals already given an AST local
        private Dictionary<int, AstAssignment> _gotoFlags; // goto flag reset at each target block index
        private List<Goto> _gotos;

        public Builder(AttributeUsage attributeUsage, ShaderDefinitions definitions, ResourceManager resources)
        {
            Definitions = definitions;
            Resources = resources;

            if (definitions.GpPassthrough)
            {
                // Passthrough geometry shaders forward these inputs whether the code reads them or not.
                int attributes = attributeUsage.PassthroughAttributes;

                while (attributes != 0)
                {
                    int index = BitOperations.TrailingZeroCount(attributes);
                    Info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.UserDefined, index));
                    attributes &= ~(1 << index);
                }

                Info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.Position));
                Info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.PointSize));
                Info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.ClipDistance));
            }
        }

        public IReadOnlyList<Goto> Gotos => _gotos;

        public void BeginFunction(int blockCount, string name, AggregateType returnType, AggregateType[] inArguments, AggregateType[] outArguments)
        {
            _loopTails = new();
            _outer = new();
            _locals = new();
            _gotoFlags = new();
            _gotos = new();

            _block = new AstBlock(AstBlockType.Main);
            _end = blockCount;
            _loopEnd = blockCount;

            Function = new StructuredFunction(_block, name, returnType, inArguments, outArguments);
        }

        public void EndFunction() => Info.Functions.Add(Function);

        public void EnterBlock(BasicBlock block)
        {
            // Close every construct that ends here.
            while (_end == block.Index)
            {
                (_block, _end, _loopEnd) = _outer.Pop();
            }

            if (_gotoFlags.TryGetValue(block.Index, out AstAssignment reset))
            {
                PlaceGotoFlagReset(block, reset);
            }

            OpenLoops(block);
        }

        public void LeaveBlock(BasicBlock block, Operation branch) => PlaceBranch(block, branch);

        /// <summary>
        /// A predecessor with a higher index is a back edge. Only the highest one is tried as a do-while (this block its head, that
        /// predecessor its tail) and only if it ends inside the current construct; if it doesn't, or a second back edge exists,
        /// this block is also a goto target and resets its flag here.
        /// </summary>
        private void OpenLoops(BasicBlock block)
        {
            bool opened = false;

            foreach (BasicBlock predecessor in block.Predecessors.OrderByDescending(x => x.Index))
            {
                if (predecessor.Index < block.Index)
                {
                    break;
                }

                if (predecessor.Index < _end && !opened)
                {
                    Open(AstBlockType.DoWhile, (Operation)predecessor.GetLastOp(), predecessor.Index + 1);
                    _loopTails.Add(predecessor);   // its branch is now the loop condition, not a goto
                    opened = true;
                }
                else
                {
                    PlaceGotoFlagReset(block, GotoFlag(block.Index));
                    break;
                }
            }
        }

        /// <summary>
        /// A forward branch that lands inside the current construct (or exactly at its end, unless that is a loop's end, where the
        /// loop condition would run) opens an if around the skipped blocks. Other branches, except loop tails, become gotos.
        /// </summary>
        private void PlaceBranch(BasicBlock block, Operation branch)
        {
            if (block.Branch == null)
            {
                return;
            }

            int target = block.Branch.Index;
            bool inRange = target < _end || (target == _end && target < _loopEnd);
            bool backwards = target <= block.Index;

            if (inRange && !backwards)
            {
                Open(AstBlockType.If, branch, target);
            }
            else if (!_loopTails.Contains(block))
            {
                AstAssignment flag = GotoFlag(target);

                // Taken condition: true for an unconditional branch, the branch condition otherwise (DoWhile sense).
                Add(AstHelper.Assign(flag.Destination, Condition(AstBlockType.DoWhile, branch)));

                AstOperation node = new(branch.Inst);
                Add(node);
                _gotos.Add(new Goto(node, flag, backwards));
            }
        }

        private AstAssignment GotoFlag(int target)
        {
            if (!_gotoFlags.TryGetValue(target, out AstAssignment reset))
            {
                reset = AstHelper.Assign(NewTemp(AggregateType.Bool), AstHelper.Const(IrConsts.False));
                _gotoFlags.Add(target, reset);
            }

            return reset;
        }

        /// <summary>Places the flag's reset at its target (once). Outside block 0 the flag is also cleared at function entry.</summary>
        private void PlaceGotoFlagReset(BasicBlock block, AstAssignment reset)
        {
            if (reset.Parent != null)
            {
                return;
            }

            Add(reset);

            if (block.Index != 0)
            {
                Function.MainBlock.AddFirst(AstHelper.Assign(reset.Destination, AstHelper.Const(IrConsts.False)));
            }
        }

        private void Open(AstBlockType type, Operation branch, int end)
        {
            AstBlock child = new(type, Condition(type, branch));

            Add(child);
            _outer.Push((_block, _end, _loopEnd));

            _block = child;
            _end = end;

            if (type == AstBlockType.DoWhile)
            {
                _loopEnd = end;
            }
        }

        /// <summary>
        /// The block condition for a branch: an if runs its body when the branch is NOT taken, a do-while repeats when it is.
        /// Unconditional branches give a constant (if: false, loop: true).
        /// </summary>
        private IAstNode Condition(AstBlockType type, Operation branch)
        {
            if (branch.Inst == IrOp.Branch)
            {
                return AstHelper.Const(type == AstBlockType.If ? IrConsts.False : IrConsts.True);
            }

            IAstNode condition = Operand(branch.GetSource(0));
            IrOp inverted = type == AstBlockType.If ? IrOp.BranchIfTrue : IrOp.BranchIfFalse;

            return branch.Inst == inverted ? new AstOperation(IrOp.LogicalNot, condition) : condition;
        }

        public void Add(IAstNode node) => _block.Add(node);

        public AstOperand NewTemp(AggregateType type)
        {
            AstOperand temp = AstHelper.Local(type);
            Function.Locals.Add(temp);
            return temp;
        }

        /// <summary>An IR operand; a constant buffer operand becomes a load of its 32-bit word (binding, field 0, vec4, element).</summary>
        public IAstNode OperandOrCbLoad(Operand operand)
        {
            if (operand.Type != OperandType.ConstantBuffer)
            {
                return Operand(operand);
            }

            int binding = Resources.GetConstantBufferBinding(operand.GetCbufSlot());
            int offset = operand.GetCbufOffset();

            Resources.SetUsedConstantBufferBinding(binding);

            IAstNode[] sources =
            [
                new AstOperand(OperandType.Constant, binding),
                new AstOperand(OperandType.Constant, 0),
                new AstOperand(OperandType.Constant, offset >> 2),
                new AstOperand(OperandType.Constant, offset & 3),
            ];

            return new AstOperation(IrOp.Load, StorageKind.ConstantBuffer, false, sources, sources.Length);
        }

        /// <summary>An IR operand as an AST operand: one AST local per IR local (added to the function's locals on first use).</summary>
        public AstOperand Operand(Operand operand)
        {
            if (operand == null)
            {
                return null;
            }

            if (operand.Type != OperandType.LocalVariable)
            {
                return new AstOperand(operand);
            }

            if (!_locals.TryGetValue(operand, out AstOperand local))
            {
                local = new AstOperand(operand);
                _locals.Add(operand, local);
                Function.Locals.Add(local);
            }

            return local;
        }
    }
}
