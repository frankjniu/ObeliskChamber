// What a translation is asked to make and what the host can do: the target language and API, the translation flags
// (compute, vertex A of a VertexA/VertexB pair, debug mode), the options the caller passes in, and the host capabilities
// the code generators read (taken once per program from the gpu accessor).
//
// Derived from Ryujinx's Translation/TargetApi, TargetLanguage, TranslationFlags, TranslationOptions and HostCapabilities
// (MIT, Copyright (c) Ryujinx Team and Contributors) with the same values. These are the translator's public API (the
// harness builds TranslationOptions), so names, values and the namespace stay as they were.

using System;

namespace Ryujinx.Graphics.Shader.Translation
{
    public enum TargetApi
    {
        OpenGL = 0,
        Vulkan = 1,
    }

    public enum TargetLanguage
    {
        Glsl = 0,
        Spirv = 1,
        Arb = 2,   // never generated: Translate throws NotImplementedException for it
    }

    [Flags]
    public enum TranslationFlags
    {
        None = 0,

        VertexA = 1 << 0,   // the first half of a VertexA/VertexB pair: no point size write, no vertex epilogue
        Compute = 1 << 1,
        DebugMode = 1 << 2, // a comment per instruction, and the structurizer keeps expressions apart
    }

    public readonly struct TranslationOptions
    {
        public TargetLanguage TargetLanguage { get; }
        public TargetApi TargetApi { get; }
        public TranslationFlags Flags { get; }

        public TranslationOptions(TargetLanguage targetLanguage, TargetApi targetApi, TranslationFlags flags)
        {
            TargetLanguage = targetLanguage;
            TargetApi = targetApi;
            Flags = flags;
        }
    }

    /// <summary>The host features the code generators need, read from the gpu accessor when a program is generated.</summary>
    class HostCapabilities
    {
        public readonly bool ReducedPrecision;
        public readonly bool SupportsFragmentShaderInterlock;
        public readonly bool SupportsFragmentShaderOrderingIntel;
        public readonly bool SupportsGeometryShaderPassthrough;
        public readonly bool SupportsShaderBallot;
        public readonly bool SupportsShaderBarrierDivergence;
        public readonly bool SupportsShaderFloat64;
        public readonly bool SupportsShaderNonUniformIndexing;
        public readonly bool SupportsTextureShadowLod;
        public readonly bool SupportsViewportMask;

        public HostCapabilities(
            bool reducedPrecision,
            bool supportsFragmentShaderInterlock,
            bool supportsFragmentShaderOrderingIntel,
            bool supportsGeometryShaderPassthrough,
            bool supportsShaderBallot,
            bool supportsShaderBarrierDivergence,
            bool supportsShaderFloat64,
            bool supportsShaderNonUniformIndexing,
            bool supportsTextureShadowLod,
            bool supportsViewportMask)
        {
            ReducedPrecision = reducedPrecision;
            SupportsFragmentShaderInterlock = supportsFragmentShaderInterlock;
            SupportsFragmentShaderOrderingIntel = supportsFragmentShaderOrderingIntel;
            SupportsGeometryShaderPassthrough = supportsGeometryShaderPassthrough;
            SupportsShaderBallot = supportsShaderBallot;
            SupportsShaderBarrierDivergence = supportsShaderBarrierDivergence;
            SupportsShaderFloat64 = supportsShaderFloat64;
            SupportsShaderNonUniformIndexing = supportsShaderNonUniformIndexing;
            SupportsTextureShadowLod = supportsTextureShadowLod;
            SupportsViewportMask = supportsViewportMask;
        }
    }
}
