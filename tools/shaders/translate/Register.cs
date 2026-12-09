// Registers as the IR names them: general purpose registers (R0-R254, RZ = 255), predicates (P0-P6, PT = 7) and flags
// (the four condition code bits, then the Ampere uniform registers UR0-63 at 4..67 and UP0-7 at 68..75, so SSA tracks
// them like any other register). TotalCount sizes the SSA's per-register tables.
//
// Derived from Ryujinx's Decoders/Register, RegisterType and RegisterConsts (MIT, Copyright (c) Ryujinx Team and
// Contributors) with the same values and results; the uniform registers are our former ampere-uniform-registers change.
// The names and namespace stay.

using System;

namespace Ryujinx.Graphics.Shader.Decoders
{
    enum RegisterType
    {
        Flag,
        Gpr,
        Predicate,
    }

    static class RegisterConsts
    {
        public const int GprsCount = 255;
        public const int PredsCount = 7;
        public const int FlagsCount = 4;
        // Ampere front end: uniform registers UR0-63 and UP0-7 are kept as extra Flag registers (index 4..67, 68..75).
        public const int UniformGprsCount = 64;
        public const int UniformPredsCount = 8;
        public const int TotalCount = GprsCount + PredsCount + FlagsCount + UniformGprsCount + UniformPredsCount;

        public const int RegisterZeroIndex = GprsCount;
        public const int PredicateTrueIndex = PredsCount;
    }

    readonly struct Register : IEquatable<Register>
    {
        public int Index { get; }

        public RegisterType Type { get; }

        public bool IsRZ => Type == RegisterType.Gpr && Index == RegisterConsts.RegisterZeroIndex;
        public bool IsPT => Type == RegisterType.Predicate && Index == RegisterConsts.PredicateTrueIndex;

        public Register(int index, RegisterType type)
        {
            Index = index;
            Type = type;
        }

        public override int GetHashCode()
        {
            return (ushort)Index | ((ushort)Type << 16);
        }

        public override bool Equals(object obj)
        {
            return obj is Register reg && Equals(reg);
        }

        public bool Equals(Register other)
        {
            return other.Index == Index &&
                   other.Type == Type;
        }
    }
}
