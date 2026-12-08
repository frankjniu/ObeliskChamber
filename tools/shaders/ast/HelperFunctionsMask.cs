// The helper functions a structured program asks the back end for (multiply-high, swizzle-add, fragment shader interlock), as
// flags; the bit values are upstream's.
//
// Derived from Ryujinx's StructuredIr/HelperFunctionsMask (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using System;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    [Flags]
    enum HelperFunctionsMask
    {
        MultiplyHighS32 = 1 << 2,
        MultiplyHighU32 = 1 << 3,
        SwizzleAdd = 1 << 10,
        FSI = 1 << 11,
    }
}
