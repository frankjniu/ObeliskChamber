// How a translated program uses a storage buffer: written or not.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/BufferUsageFlags (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using System;

namespace Ryujinx.Graphics.Shader
{
    /// <summary>
    /// Flags that indicate how a buffer will be used in a shader.
    /// </summary>
    [Flags]
    public enum BufferUsageFlags : byte
    {
        None = 0,

        /// <summary>
        /// Buffer is written to.
        /// </summary>
        Write = 1 << 0,
    }
}
