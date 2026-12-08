// The memory layout of a declared buffer: std140 or std430.
//
// Derived from Ryujinx's StructuredIr/BufferLayout (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    enum BufferLayout
    {
        Std140,
        Std430,
    }
}
