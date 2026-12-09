// One SPIR-V instruction: opcode, result id, result type and operands. A result id is given when the instruction is placed in the
// module (Module.cs), so an instruction can be referred to before it is placed (a branch to a label made later); ids are written
// when the module is written. Ours (see Operands.cs).
using System;
using System.Collections.Generic;
using System.IO;
using static Spv.Specification;

namespace Nx.Shaders.Spirv
{
    public sealed class Instruction : IOperand, IEquatable<Instruction>
    {
        public const uint InvalidId = uint.MaxValue;

        private readonly Instruction _resultType;
        private readonly List<IOperand> _operands = new(4);

        public Op Opcode { get; }

        public uint Id { get; internal set; }

        internal Instruction(Op opcode, uint id, Instruction resultType)
        {
            Opcode = opcode;
            Id = id;
            _resultType = resultType;
        }

        public ushort WordCount => 1;   // as an operand: its id

        internal void AddOperand(IOperand value) => _operands.Add(value);

        internal void AddOperand(ReadOnlySpan<IOperand> values)
        {
            foreach (IOperand v in values) _operands.Add(v);
        }

        internal void AddOperand(ReadOnlySpan<Instruction> values)
        {
            foreach (Instruction v in values) _operands.Add(v);
        }

        internal void AddOperand(ReadOnlySpan<LiteralInteger> values)
        {
            foreach (LiteralInteger v in values) _operands.Add(v);
        }

        internal void AddOperand(string value) => _operands.Add(new LiteralString(value));

        internal void AddOperand(Enum value) => _operands.Add((LiteralInteger)value);

        private ushort TotalWords()
        {
            int words = 1 + (Id != InvalidId ? 1 : 0) + (_resultType != null ? 1 : 0);
            foreach (IOperand o in _operands) words += o.WordCount;
            return (ushort)words;
        }

        internal void Write(BinaryWriter writer)
        {
            writer.Write((ushort)Opcode);
            writer.Write(TotalWords());
            _resultType?.WriteOperand(writer);
            if (Id != InvalidId) writer.Write(Id);
            foreach (IOperand o in _operands) o.WriteOperand(writer);
        }

        public void WriteOperand(BinaryWriter writer)
        {
            if (Id == InvalidId)
            {
                throw new InvalidOperationException(Opcode switch
                {
                    Op.OpVariable => "a variable was used before AddLocalVariable / AddGlobalVariable placed it",
                    Op.OpLabel => "a label was used but never placed with AddLabel",
                    _ => $"{Opcode} has no result id",
                });
            }

            writer.Write(Id);
        }

        // ---- equality: types and constants are shared by content (Module.AddTypeDeclaration / AddConstant) ----

        internal bool SameOperands(Instruction other)
        {
            if (_operands.Count != other._operands.Count) return false;
            for (int i = 0; i < _operands.Count; i++)
            {
                if (!_operands[i].Equals(other._operands[i])) return false;
            }

            return true;
        }

        internal bool SameResultType(Instruction other) =>
            _resultType.Opcode == other._resultType.Opcode && _resultType.SameOperands(other._resultType);

        internal int OperandsHash()
        {
            HashCode h = new();
            foreach (IOperand o in _operands) h.Add(o.GetHashCode());
            return h.ToHashCode();
        }

        internal int ResultTypeHash() => HashCode.Combine(_resultType.Opcode, _resultType.OperandsHash());

        // as an operand: the same id, result type and operands
        public bool Equals(Instruction other)
        {
            if (other is null || Id != other.Id) return false;
            if ((_resultType == null) != (other._resultType == null)) return false;
            if (_resultType != null && !_resultType.Equals(other._resultType)) return false;
            return SameOperands(other);
        }

        public bool Equals(IOperand other) => other is Instruction i && Equals(i);
        public override bool Equals(object obj) => obj is Instruction i && Equals(i);
        public override int GetHashCode() => HashCode.Combine(Opcode, Id);
        public override string ToString() => $"%{(Id == InvalidId ? "?" : Id.ToString())} = {Opcode}({string.Join(", ", _operands)})";
    }
}
