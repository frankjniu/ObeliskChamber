// Fixed numbers of the guest GPU: the constant-buffer size, the attribute count and mask, and where NVN's driver writes the
// base vertex, base instance and draw index in c[0].
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/Constants (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader
{
    static class Constants
    {
        public const int ConstantBufferSize = 0x10000; // In bytes

        public const int MaxAttributes = 16;
        public const int AllAttributesMask = (int)(uint.MaxValue >> (32 - MaxAttributes));

        public const int NvnBaseVertexByteOffset = 0x640;
        public const int NvnBaseInstanceByteOffset = 0x644;
        public const int NvnDrawIndexByteOffset = 0x648;
    }
}
