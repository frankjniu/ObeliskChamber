// A descriptor set and binding, as one value.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/SetBindingPair (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader
{
    public readonly record struct SetBindingPair(int SetIndex, int Binding);
}
