// How a translated program uses a texture or image: resolution scaling, image store, coherent.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/TextureUsageFlags (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using System;

namespace Ryujinx.Graphics.Shader
{
    /// <summary>
    /// Flags that indicate how a texture will be used in a shader.
    /// </summary>
    [Flags]
    public enum TextureUsageFlags
    {
        None = 0,

        // Integer sampled textures must be noted for resolution scaling.
        ResScaleUnsupported = 1 << 0,
        NeedsScaleValue = 1 << 1,
        ImageStore = 1 << 2,
        ImageCoherent = 1 << 3,
    }
}
