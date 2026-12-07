// Operands of a SPIR-V instruction: result ids (Instruction), literal numbers (LiteralInteger) and literal strings (LiteralString).
// Equality is by content, with a number's kind part of it (an int 1 and a uint 1 are different literals), so that types and
// constants are shared exactly when their words would be the same kind of value. Ours; the shape of the API follows the one the
// translator's back end was written against (Ryujinx's Spv.Generator, MIT), so the back end's code stays as it is.
using System;
using System.IO;
using System.Text;

namespace Nx.Shaders.Spirv
{
    public interface IOperand : IEquatable<IOperand>
    {
        ushort WordCount { get; }

        void WriteOperand(BinaryWriter writer);
    }

    public sealed class LiteralInteger : IOperand, IEquatable<LiteralInteger>
    {
        private enum Kind : byte { Int32, UInt32, Int64, UInt64, Float32, Float64 }

        private readonly Kind _kind;
        private readonly ulong _bits;

        public ushort WordCount { get; }

        private LiteralInteger(ulong bits, Kind kind, ushort words)
        {
            _bits = bits;
            _kind = kind;
            WordCount = words;
        }

        public static implicit operator LiteralInteger(int value) => new((ulong)value, Kind.Int32, 1);
        public static implicit operator LiteralInteger(uint value) => new(value, Kind.UInt32, 1);
        public static implicit operator LiteralInteger(long value) => new((ulong)value, Kind.Int64, 2);
        public static implicit operator LiteralInteger(ulong value) => new(value, Kind.UInt64, 2);
        public static implicit operator LiteralInteger(float value) => new(BitConverter.SingleToUInt32Bits(value), Kind.Float32, 1);
        public static implicit operator LiteralInteger(double value) => new(BitConverter.DoubleToUInt64Bits(value), Kind.Float64, 2);
        // enumerants and booleans are one 32-bit word (TypeInt's signedness is a bool)
        public static implicit operator LiteralInteger(Enum value) => new((ulong)(int)(object)value, Kind.Int32, 1);
        public static implicit operator LiteralInteger(bool value) => new(value ? 1UL : 0UL, Kind.Int32, 1);

        public static LiteralInteger CreateForEnum<T>(T value) where T : Enum => value;

        public void WriteOperand(BinaryWriter writer)
        {
            if (WordCount == 1)
            {
                writer.Write((uint)_bits);
            }
            else
            {
                writer.Write(_bits);
            }
        }

        public bool Equals(LiteralInteger other) => other is not null && _kind == other._kind && _bits == other._bits;
        public bool Equals(IOperand other) => other is LiteralInteger l && Equals(l);
        public override bool Equals(object obj) => obj is LiteralInteger l && Equals(l);
        public override int GetHashCode() => HashCode.Combine(1, _bits);
        public override string ToString() => _kind switch
        {
            Kind.Float32 => BitConverter.UInt32BitsToSingle((uint)_bits).ToString(),
            Kind.Float64 => BitConverter.UInt64BitsToDouble(_bits).ToString(),
            _ => _bits.ToString(),
        };
    }

    public sealed class LiteralString : IOperand, IEquatable<LiteralString>
    {
        private readonly string _value;

        public LiteralString(string value)
        {
            _value = value;
        }

        // nul-terminated, padded to whole words
        public ushort WordCount => (ushort)(_value.Length / 4 + 1);

        public void WriteOperand(BinaryWriter writer)
        {
            writer.Write(_value.AsSpan());   // ASCII writer: one byte a character
            Span<byte> padding = stackalloc byte[4 - Encoding.ASCII.GetByteCount(_value) % 4];
            padding.Clear();
            writer.Write(padding);
        }

        public bool Equals(LiteralString other) => other is not null && _value == other._value;
        public bool Equals(IOperand other) => other is LiteralString s && Equals(s);
        public override bool Equals(object obj) => obj is LiteralString s && Equals(s);
        public override int GetHashCode() => HashCode.Combine(2, _value);
        public override string ToString() => _value;
    }
}
