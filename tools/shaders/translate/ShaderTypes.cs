// Small shared types of the translator: the aggregate (element and vector) types resource and I/O definitions use, the
// feature flags a program collects while it is decoded and emitted, the names of the generated helper functions, the
// Maxwell attribute addresses, a program's I/O usage summary (for vertex and geometry as compute) and one transform
// feedback output slot.
//
// Derived from Ryujinx's Translation/AggregateType, FeatureFlags, HelperFunctionName, AttributeConsts, IoUsage and
// TransformFeedbackOutput (MIT, Copyright (c) Ryujinx Team and Contributors) with the same values and results.

using System;

namespace Ryujinx.Graphics.Shader.Translation
{
    /// <summary>Element type in the low byte, vector size in bits 8..9, array flag in bit 10.</summary>
    [Flags]
    enum AggregateType
    {
        Invalid = 0,
        Void = 1,
        Bool = 2,
        FP32 = 3,
        FP64 = 4,
        S32 = 5,
        U32 = 6,

        ElementTypeMask = 0xff,

        ElementCountShift = 8,
        ElementCountMask = 3 << ElementCountShift,

        Scalar = 0 << ElementCountShift,
        Vector2 = 1 << ElementCountShift,
        Vector3 = 2 << ElementCountShift,
        Vector4 = 3 << ElementCountShift,

        Array = 1 << 10,
    }

    static class AggregateTypeExtensions
    {
        /// <summary>Size of one element times the vector size; 0 for Void and Invalid. The array flag is not counted.</summary>
        public static int GetSizeInBytes(this AggregateType type)
        {
            int elementSize = (type & AggregateType.ElementTypeMask) switch
            {
                AggregateType.Bool or AggregateType.FP32 or AggregateType.S32 or AggregateType.U32 => 4,
                AggregateType.FP64 => 8,
                _ => 0,
            };

            int components = (type & AggregateType.ElementCountMask) switch
            {
                AggregateType.Vector2 => 2,
                AggregateType.Vector3 => 3,
                AggregateType.Vector4 => 4,
                _ => 1,
            };

            return elementSize * components;
        }
    }

    /// <summary>
    /// Features used by the shader that are important for the code generator to know in advance.
    /// These typically change the declarations in the shader header.
    /// </summary>
    [Flags]
    public enum FeatureFlags
    {
        None = 0,

        FragCoordXY = 1 << 1,   // affected by resolution scaling
        Bindless = 1 << 2,
        InstanceId = 1 << 3,
        DrawParameters = 1 << 4,
        RtLayer = 1 << 5,
        Shuffle = 1 << 6,
        ViewportIndex = 1 << 7,
        ViewportMask = 1 << 8,
        FixedFuncAttr = 1 << 9,
        LocalMemory = 1 << 10,
        SharedMemory = 1 << 11,
        Store = 1 << 12,
        VtgAsCompute = 1 << 13,
    }

    /// <summary>The helper functions the translator can generate (their ids come from HelperFunctionManager).</summary>
    enum HelperFunctionName
    {
        Invalid = 0,

        ConvertDoubleToFloat,
        ConvertFloatToDouble,
        SharedAtomicMaxS32,
        SharedAtomicMinS32,
        SharedStore8,
        SharedStore16,
        Shuffle,
        ShuffleDown,
        ShuffleUp,
        ShuffleXor,
        TexelFetchScale,
        TextureSizeUnscale,
    }

    /// <summary>Byte addresses of the Maxwell attribute space (ALD/AST/IPA operands).</summary>
    static class AttributeConsts
    {
        public const int PrimitiveId = 0x060;
        public const int Layer = 0x064;
        public const int ViewportIndex = 0x068;
        public const int PositionX = 0x070;
        public const int PositionY = 0x074;
        public const int FrontColorDiffuseR = 0x280;
        public const int BackColorDiffuseR = 0x2a0;
        public const int ClipDistance0 = 0x2c0;
        public const int ClipDistance1 = 0x2c4;
        public const int ClipDistance2 = 0x2c8;
        public const int ClipDistance3 = 0x2cc;
        public const int ClipDistance4 = 0x2d0;
        public const int ClipDistance5 = 0x2d4;
        public const int ClipDistance6 = 0x2d8;
        public const int ClipDistance7 = 0x2dc;
        public const int FogCoord = 0x2e8;
        public const int TessCoordX = 0x2f0;
        public const int TessCoordY = 0x2f4;
        public const int InstanceId = 0x2f8;
        public const int VertexId = 0x2fc;
        public const int TexCoordCount = 10;
        public const int TexCoordBase = 0x300;
        public const int TexCoordEnd = TexCoordBase + TexCoordCount * 16;
        public const int ViewportMask = 0x3a0;
        public const int FrontFacing = 0x3fc;

        public const int UserAttributesCount = 32;
        public const int UserAttributeBase = 0x80;
        public const int UserAttributeEnd = UserAttributeBase + UserAttributesCount * 16;

        public const int UserAttributePerPatchBase = 0x18;
        public const int UserAttributePerPatchEnd = 0x200;
    }

    /// <summary>What a program reads or writes of the vertex outputs: decides the per-vertex layout of vertex and geometry as compute.</summary>
    readonly struct IoUsage
    {
        private readonly FeatureFlags _usedFeatures;

        public readonly bool UsesRtLayer => _usedFeatures.HasFlag(FeatureFlags.RtLayer);
        public readonly bool UsesViewportIndex => _usedFeatures.HasFlag(FeatureFlags.ViewportIndex);
        public readonly bool UsesViewportMask => _usedFeatures.HasFlag(FeatureFlags.ViewportMask);
        public readonly byte ClipDistancesWritten { get; }
        public readonly int UserDefinedMap { get; }

        public IoUsage(FeatureFlags usedFeatures, byte clipDistancesWritten, int userDefinedMap)
        {
            _usedFeatures = usedFeatures;
            ClipDistancesWritten = clipDistancesWritten;
            UserDefinedMap = userDefinedMap;
        }

        public readonly IoUsage Combine(IoUsage other) => new(
            _usedFeatures | other._usedFeatures,
            (byte)(ClipDistancesWritten | other.ClipDistancesWritten),
            UserDefinedMap | other.UserDefinedMap);
    }

    /// <summary>Where one output word goes in transform feedback: buffer, byte offset in the vertex, vertex stride. Default = not captured.</summary>
    readonly struct TransformFeedbackOutput
    {
        public readonly bool Valid;
        public readonly int Buffer;
        public readonly int Offset;
        public readonly int Stride;

        public TransformFeedbackOutput(int buffer, int offset, int stride)
        {
            Valid = true;
            Buffer = buffer;
            Offset = offset;
            Stride = stride;
        }
    }
}
