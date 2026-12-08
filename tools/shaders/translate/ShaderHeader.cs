// The Maxwell shader program header (SPH, 0x50 bytes before a graphics program's first instruction): stage, local
// memory sizes, geometry output topology and vertex count, the fragment input interpolation map (IMAP) and the fragment
// outputs written (OMAP). Only the fields the translator reads are decoded; the layout is NVIDIA's clc097sph.h (SPH v3;
// the Ampere front end reads the same first 0x50 bytes of SPH v4).
//
// Derived from Ryujinx's Translation/ShaderHeader (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using System;
using System.Runtime.InteropServices;

namespace Ryujinx.Graphics.Shader.Translation
{
    /// <summary>Fragment input interpolation of one attribute component, as the IMAP stores it (2 bits).</summary>
    enum PixelImap
    {
        Unused = 0,
        Constant = 1,
        Perspective = 2,
        ScreenLinear = 3,
    }

    /// <summary>The interpolation of the four components of one generic fragment input.</summary>
    readonly struct ImapPixelType
    {
        public PixelImap X { get; }
        public PixelImap Y { get; }
        public PixelImap Z { get; }
        public PixelImap W { get; }

        public ImapPixelType(PixelImap x, PixelImap y, PixelImap z, PixelImap w)
        {
            X = x;
            Y = y;
            Z = z;
            W = w;
        }

        /// <summary>The first component's interpolation that is not Unused (W's, even if unused, when all are).</summary>
        public PixelImap GetFirstUsedType()
        {
            if (X != PixelImap.Unused) return X;
            if (Y != PixelImap.Unused) return Y;
            if (Z != PixelImap.Unused) return Z;
            return W;
        }
    }

    class ShaderHeader
    {
        private const int GenericInputCount = 32;
        private const int ImapWord = 6;           // words 6..13: 2 bits per component of generic inputs 0..31
        private const int OmapTargetWord = 18;    // 4 bits per render target: components written
        private const int OmapWord = 19;          // bit 0 sample mask, bit 1 depth

        public int SphType { get; }
        public int Version { get; }
        public ShaderStage Stage { get; }
        public bool MrtEnable { get; }
        public bool KillsPixels { get; }
        public bool DoesGlobalStore { get; }
        public int SassVersion { get; }
        public bool GpPassthrough { get; }
        public bool DoesLoadOrStore { get; }
        public bool DoesFp64 { get; }
        public int StreamOutMask { get; }

        public int ShaderLocalMemoryLowSize { get; }
        public int PerPatchAttributeCount { get; }
        public int ShaderLocalMemoryHighSize { get; }
        public int ThreadsPerInputPrimitive { get; }
        public int ShaderLocalMemoryCrsSize { get; }
        public OutputTopology OutputTopology { get; }
        public int MaxOutputVertexCount { get; }
        public int StoreReqStart { get; }
        public int StoreReqEnd { get; }

        public ImapPixelType[] ImapTypes { get; }

        public int OmapTargets { get; }
        public bool OmapSampleMask { get; }
        public bool OmapDepth { get; }

        public ShaderHeader(IGpuAccessor gpuAccessor, ulong address)
        {
            ReadOnlySpan<int> words = MemoryMarshal.Cast<ulong, int>(gpuAccessor.GetCode(address, 0x50));

            int word0 = words[0];
            int word1 = words[1];
            int word2 = words[2];
            int word3 = words[3];
            int word4 = words[4];

            SphType = Bits(word0, 0, 5);
            Version = Bits(word0, 5, 5);
            Stage = (ShaderStage)Bits(word0, 10, 4);

            // Compute has no SPH; a header that says so is invalid and taken as vertex.
            if (Stage == ShaderStage.Compute)
            {
                Stage = ShaderStage.Vertex;
            }

            MrtEnable = Bit(word0, 14);
            KillsPixels = Bit(word0, 15);
            DoesGlobalStore = Bit(word0, 16);
            SassVersion = Bits(word0, 17, 4);
            GpPassthrough = Bit(word0, 24);
            DoesLoadOrStore = Bit(word0, 26);
            DoesFp64 = Bit(word0, 27);
            StreamOutMask = Bits(word0, 28, 4);

            ShaderLocalMemoryLowSize = Bits(word1, 0, 24);
            PerPatchAttributeCount = Bits(word1, 24, 8);
            ShaderLocalMemoryHighSize = Bits(word2, 0, 24);
            ThreadsPerInputPrimitive = Bits(word2, 24, 8);
            ShaderLocalMemoryCrsSize = Bits(word3, 0, 24);
            OutputTopology = (OutputTopology)Bits(word3, 24, 4);
            MaxOutputVertexCount = Bits(word4, 0, 12);
            StoreReqStart = Bits(word4, 12, 8);
            StoreReqEnd = Bits(word4, 24, 8);

            ImapTypes = new ImapPixelType[GenericInputCount];

            for (int i = 0; i < GenericInputCount; i++)
            {
                int imap = (byte)(words[ImapWord + (i >> 2)] >> ((i & 3) * 8));

                ImapTypes[i] = new ImapPixelType(
                    (PixelImap)(imap & 3),
                    (PixelImap)((imap >> 2) & 3),
                    (PixelImap)((imap >> 4) & 3),
                    (PixelImap)((imap >> 6) & 3));
            }

            OmapTargets = words[OmapTargetWord];
            OmapSampleMask = Bit(words[OmapWord], 0);
            OmapDepth = Bit(words[OmapWord], 1);
        }

        private static int Bits(int word, int lsb, int length) => (int)(((uint)word >> lsb) & (uint.MaxValue >> (32 - length)));

        private static bool Bit(int word, int bit) => (((uint)word >> bit) & 1) != 0;
    }
}
