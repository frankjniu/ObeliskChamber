// The tessellation patch types (isolines, triangles, quads), with upstream's values.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/TessPatchType (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader
{
    public enum TessPatchType
    {
        Isolines = 0,
        Triangles = 1,
        Quads = 2,
    }
}
