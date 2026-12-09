// The alpha test comparisons of the graphics state (never, less, equal, ..., always), with upstream's values (Never = 1).
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/AlphaTestOp (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader
{
    public enum AlphaTestOp
    {
        Never = 1,
        Less,
        Equal,
        LessOrEqual,
        Greater,
        NotEqual,
        GreaterOrEqual,
        Always,
    }
}
