// Register arguments of called functions (Maxwell CAL targets, before SSA). A function body reads and writes the caller's
// registers; here each one gets explicit arguments instead:
// - RunPass (on the callee) finds the registers it may read before writing (inputs) and those it may write (outputs) by a
//   dataflow over its blocks, then copies the inputs from arguments at the top of the entry block and the outputs to
//   arguments before each return. Outputs not written on every path to a return are inputs too, so their value passes
//   through unchanged.
// - FixupCalls (on each caller) appends the callee's input registers to each call's sources and its output registers to its
//   destinations (after an empty first destination, the call's own result).
//
// Derived from Ryujinx's Translation/RegisterUsage (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results:
// the same argument order (GPRs, then predicates, then flags, each by index) and the same copies. Kept as it was: a flag's mask
// bit is its index modulo 64, so Ampere uniform registers kept as flags above 63 (uniform GPRs 4..66, uniform predicates from 68) share
// bits with lower flags, and ArgumentOrder would name flag (index - 64) as the argument. Unreachable today: the Ampere front
// end makes no calls.

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Numerics;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class RegisterUsage
    {
        /// <summary>A function's register arguments: InArguments are read from arguments 0.., OutArguments written after them.</summary>
        public readonly struct FunctionRegisterUsage
        {
            public Register[] InArguments { get; }
            public Register[] OutArguments { get; }

            public FunctionRegisterUsage(Register[] inArguments, Register[] outArguments)
            {
                InArguments = inArguments;
                OutArguments = outArguments;
            }
        }

        // A set of registers: four words of GPR bits, one of predicates, one of flags (word order is argument order).
        private readonly struct RegSet : IEquatable<RegSet>
        {
            public const int WordCount = 6;
            private const int PredWord = 4;
            private const int FlagWord = 5;

            private readonly long _g0, _g1, _g2, _g3, _pred, _flag;

            public static RegSet All => new(-1L, -1L, -1L, -1L, -1L, -1L);

            private RegSet(long g0, long g1, long g2, long g3, long pred, long flag)
            {
                _g0 = g0;
                _g1 = g1;
                _g2 = g2;
                _g3 = g3;
                _pred = pred;
                _flag = flag;
            }

            public static RegSet Of(Register register)
            {
                long g0 = 0, g1 = 0, g2 = 0, g3 = 0, pred = 0, flag = 0;

                // C# masks shift counts to 6 bits: index 64+ wraps (see the header).
                switch (register.Type)
                {
                    case RegisterType.Gpr:
                        long bit = 1L << (register.Index & 63);

                        switch (register.Index >> 6)
                        {
                            case 0: g0 = bit; break;
                            case 1: g1 = bit; break;
                            case 2: g2 = bit; break;
                            case 3: g3 = bit; break;
                            default: throw new IndexOutOfRangeException();
                        }

                        break;
                    case RegisterType.Predicate:
                        pred = 1L << register.Index;
                        break;
                    case RegisterType.Flag:
                        flag = 1L << register.Index;
                        break;
                }

                return new RegSet(g0, g1, g2, g3, pred, flag);
            }

            public long Word(int index) => index switch
            {
                0 => _g0,
                1 => _g1,
                2 => _g2,
                3 => _g3,
                PredWord => _pred,
                FlagWord => _flag,
                _ => throw new ArgumentOutOfRangeException(nameof(index)),
            };

            // The registers of a word's bit 0.
            public static (RegisterType Type, int BaseIndex) WordBase(int index) => index switch
            {
                < PredWord => (RegisterType.Gpr, index * 64),
                PredWord => (RegisterType.Predicate, 0),
                _ => (RegisterType.Flag, 0),
            };

            public static RegSet operator &(RegSet x, RegSet y) =>
                new(x._g0 & y._g0, x._g1 & y._g1, x._g2 & y._g2, x._g3 & y._g3, x._pred & y._pred, x._flag & y._flag);

            public static RegSet operator |(RegSet x, RegSet y) =>
                new(x._g0 | y._g0, x._g1 | y._g1, x._g2 | y._g2, x._g3 | y._g3, x._pred | y._pred, x._flag | y._flag);

            public static RegSet operator ~(RegSet x) => new(~x._g0, ~x._g1, ~x._g2, ~x._g3, ~x._pred, ~x._flag);

            public static bool operator ==(RegSet x, RegSet y) => x.Equals(y);

            public static bool operator !=(RegSet x, RegSet y) => !x.Equals(y);

            public bool Equals(RegSet other) =>
                _g0 == other._g0 && _g1 == other._g1 && _g2 == other._g2 && _g3 == other._g3 &&
                _pred == other._pred && _flag == other._flag;

            public override bool Equals(object obj) => obj is RegSet other && Equals(other);

            public override int GetHashCode() => HashCode.Combine(_g0, _g1, _g2, _g3, _pred, _flag);
        }

        public static FunctionRegisterUsage RunPass(ControlFlowGraph cfg)
        {
            int count = cfg.Blocks.Length;

            // Per block: registers read before written in it (localIn) and written in it (localOut).
            RegSet[] localIn = new RegSet[count];
            RegSet[] localOut = new RegSet[count];

            foreach (BasicBlock block in cfg.Blocks)
            {
                for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                {
                    Operation operation = node.Value as Operation;

                    for (int i = 0; i < operation.SourcesCount; i++)
                    {
                        Operand source = operation.GetSource(i);

                        if (source.Type == OperandType.Register)
                        {
                            localIn[block.Index] |= RegSet.Of(source.GetRegister()) & ~localOut[block.Index];
                        }
                    }

                    for (int i = 0; i < operation.DestsCount; i++)
                    {
                        Operand dest = operation.GetDest(i);

                        if (dest != null && dest.Type == OperandType.Register)
                        {
                            localOut[block.Index] |= RegSet.Of(dest.GetRegister());
                        }
                    }
                }
            }

            // Per block: registers written on every path into it (mustOut, at its start), written on some path up to its end
            // (mayOut), and needed from the caller at its start (inputs: read from there on without a write on every path
            // before, or written on only some of the paths into it).
            RegSet[] mustOut = new RegSet[count];
            RegSet[] mayOut = new RegSet[count];
            RegSet[] inputs = new RegSet[count];

            RegSet allOutputs = default;           // written anywhere
            RegSet writtenOnAllReturns = RegSet.All; // written on every path to every return

            bool firstPass = true;
            bool changed;

            do
            {
                changed = false;

                // Forward, in reverse post-order.
                for (int index = cfg.PostOrderBlocks.Length - 1; index >= 0; index--)
                {
                    BasicBlock block = cfg.PostOrderBlocks[index];

                    if (block.Predecessors.Count == 0)
                    {
                        if (Exchange(mayOut, block.Index, localOut[block.Index]))
                        {
                            allOutputs |= localOut[block.Index];
                            changed = true;
                        }

                        continue;
                    }

                    BasicBlock first = block.Predecessors[0];
                    RegSet must = localOut[first.Index] | mustOut[first.Index];
                    RegSet may = mayOut[first.Index];

                    for (int p = 1; p < block.Predecessors.Count; p++)
                    {
                        BasicBlock pred = block.Predecessors[p];

                        must &= localOut[pred.Index] | mustOut[pred.Index];
                        may |= mayOut[pred.Index];
                    }

                    inputs[block.Index] |= may & ~must;

                    // After the first pass, a block's must-set only shrinks (loops start from "nothing written").
                    if (!firstPass)
                    {
                        must &= mustOut[block.Index];
                    }

                    if (EndsWithReturn(block))
                    {
                        writtenOnAllReturns &= must | localOut[block.Index];
                    }

                    if (Exchange(mustOut, block.Index, must))
                    {
                        changed = true;
                    }

                    may |= localOut[block.Index];

                    if (Exchange(mayOut, block.Index, mayOut[block.Index] | may))
                    {
                        allOutputs |= may;
                        changed = true;
                    }
                }

                // Backward, in post-order: a block needs what it reads first and what its successors need, minus what is
                // surely written before it.
                for (int index = 0; index < cfg.PostOrderBlocks.Length; index++)
                {
                    BasicBlock block = cfg.PostOrderBlocks[index];

                    RegSet needed = localIn[block.Index];

                    if (block.Next != null)
                    {
                        needed |= inputs[block.Next.Index];
                    }

                    if (block.Branch != null)
                    {
                        needed |= inputs[block.Branch.Index];
                    }

                    needed &= ~mustOut[block.Index];

                    if (Exchange(inputs, block.Index, inputs[block.Index] | needed))
                    {
                        changed = true;
                    }
                }

                firstPass = false;
            }
            while (changed);

            List<Register> inArguments = [];
            List<Register> outArguments = [];

            foreach (BasicBlock block in cfg.Blocks)
            {
                // Only the entry has no predecessor.
                if (block.Predecessors.Count == 0)
                {
                    LoadArguments(block, inputs[block.Index] | (allOutputs & ~writtenOnAllReturns), inArguments);
                }

                if (EndsWithReturn(block))
                {
                    StoreArguments(block, allOutputs, inArguments.Count, outArguments);
                }
            }

            return new FunctionRegisterUsage(inArguments.ToArray(), outArguments.ToArray());
        }

        public static void FixupCalls(BasicBlock[] blocks, FunctionRegisterUsage[] frus)
        {
            foreach (BasicBlock block in blocks)
            {
                for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                {
                    Operation operation = node.Value as Operation;

                    if (operation.Inst != IrOp.Call)
                    {
                        continue;
                    }

                    Operand functionId = operation.GetSource(0);

                    Debug.Assert(functionId.Type == OperandType.Constant);

                    FunctionRegisterUsage fru = frus[functionId.Value];

                    Operand[] inRegs = new Operand[fru.InArguments.Length];

                    for (int i = 0; i < inRegs.Length; i++)
                    {
                        inRegs[i] = OperandHelper.Register(fru.InArguments[i]);
                    }

                    operation.AppendSources(inRegs);

                    // Destination 0 is the call's own result, none here.
                    Operand[] outRegs = new Operand[1 + fru.OutArguments.Length];

                    for (int i = 0; i < fru.OutArguments.Length; i++)
                    {
                        outRegs[1 + i] = OperandHelper.Register(fru.OutArguments[i]);
                    }

                    operation.AppendDests(outRegs);
                }
            }
        }

        // Copies argument 0.. to each register of the set at the top of the block, in argument order. The first call
        // (the entry block) fills the argument list.
        private static void LoadArguments(BasicBlock block, RegSet registers, List<Register> inArguments)
        {
            bool fillList = inArguments.Count == 0;
            LinkedListNode<INode> last = null;
            int argIndex = 0;

            foreach (Register register in ArgumentOrder(registers))
            {
                if (fillList)
                {
                    inArguments.Add(register);
                }

                Operation copy = new(IrOp.Copy, OperandHelper.Register(register), OperandHelper.Argument(argIndex++));

                last = last == null ? block.Operations.AddFirst(copy) : block.Operations.AddAfter(last, copy);
            }

            Debug.Assert(argIndex <= inArguments.Count);
        }

        // Copies each register of the set to the arguments after the inputs, before the block's last operation (its return).
        // The first call fills the output list.
        private static void StoreArguments(BasicBlock block, RegSet registers, int inArgumentsCount, List<Register> outArguments)
        {
            bool fillList = outArguments.Count == 0;
            LinkedListNode<INode> last = null;
            int argIndex = inArgumentsCount;

            foreach (Register register in ArgumentOrder(registers))
            {
                if (fillList)
                {
                    outArguments.Add(register);
                }

                Operation copy = new(IrOp.Copy, OperandHelper.Argument(argIndex++), OperandHelper.Register(register));

                last = last == null ? block.Operations.AddBefore(block.Operations.Last, copy) : block.Operations.AddAfter(last, copy);
            }

            Debug.Assert(argIndex <= inArgumentsCount + outArguments.Count);
        }

        // GPRs, then predicates, then flags; each by index (lowest bit first).
        private static IEnumerable<Register> ArgumentOrder(RegSet registers)
        {
            for (int word = 0; word < RegSet.WordCount; word++)
            {
                (RegisterType type, int baseIndex) = RegSet.WordBase(word);

                long bits = registers.Word(word);

                while (bits != 0)
                {
                    int bit = BitOperations.TrailingZeroCount(bits);

                    bits &= ~(1L << bit);

                    yield return new Register(baseIndex + bit, type);
                }
            }
        }

        private static bool EndsWithReturn(BasicBlock block)
        {
            return block.GetLastOp() is Operation operation && operation.Inst == IrOp.Return;
        }

        // Stores the value; true if it changed.
        private static bool Exchange(RegSet[] sets, int index, RegSet value)
        {
            RegSet old = sets[index];

            sets[index] = value;

            return old != value;
        }
    }
}
