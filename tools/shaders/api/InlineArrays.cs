// Fixed-length arrays held inline in a struct, for the graphics state (32 vertex attribute types, 8 fragment output types)
// and the layouts of the support and vertex info buffers (8 BGRA flags, 73 render scales, 32 vertex strides and offsets).
// Elements are laid out one after another like the fields of upstream's Array8/Array32/Array73 (Ryujinx.Common's
// StructArrayHelpers, which these replace), so the buffers' C# sizes and field offsets are unchanged; the SPIR-V layout of
// the buffers comes from their GetStructureType, not from these. Indexing (arr[i], a ref to the element) and the default
// value (all zero) are the language's own for [InlineArray] structs.

using System.Runtime.CompilerServices;

namespace Ryujinx.Graphics.Shader
{
    /// <summary>Eight elements of <typeparamref name="T"/>, inline.</summary>
    [InlineArray(8)]
    public struct Array8<T>
    {
        private T _element0;
    }

    /// <summary>32 elements of <typeparamref name="T"/>, inline.</summary>
    [InlineArray(32)]
    public struct Array32<T>
    {
        private T _element0;
    }

    /// <summary>73 elements of <typeparamref name="T"/>, inline (the support buffer's render scales: 1 + 64 + 8).</summary>
    [InlineArray(73)]
    public struct Array73<T>
    {
        private T _element0;
    }
}
