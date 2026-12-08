// The tessellation spacings (equal, fractional even, fractional odd), with upstream's values.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/TessSpacing (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader
{
    public enum TessSpacing
    {
        EqualSpacing = 0,
        FractionalEventSpacing = 1,
        FractionalOddSpacing = 2,
    }

    static class TessSpacingExtensions
    {
        extension(TessSpacing spacing)
        {
            public string Glsl => spacing switch
            {
                TessSpacing.FractionalEventSpacing => "fractional_even_spacing",
                TessSpacing.FractionalOddSpacing => "fractional_odd_spacing",
                _ => "equal_spacing",
            };
        }
    }
}
