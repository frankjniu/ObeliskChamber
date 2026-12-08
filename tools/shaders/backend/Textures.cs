// Our SPIR-V back end: texture sampling, fetches, gathers and queries, and storage image loads, stores and atomics. Output order
// and ids match Ryujinx's CodeGen/Spirv Instructions (MIT), which this replaced; see Emitter.cs.
//
// A texture operation's sources are, in order: the texture's array index (indexed bindings only), the sampler's array index
// (separate samplers that are indexed), the coordinates (array layer last), then per the operation's flags the depth reference,
// the derivatives, the sample or LOD, the offsets, the LOD bias and the gather component.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using Nx.Shaders.Spirv;
using System.Collections.Generic;
using System.Numerics;
using static Spv.Specification;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    static class Textures
    {
        /// <summary>Reads a texture operation's sources in order.</summary>
        private sealed class Sources(Emitter e, AstTextureOperation op)
        {
            public int Next;

            public SpvId Read(AggregateType type) => e.Get(type, op.GetSource(Next++));

            /// <summary>
            /// <paramref name="count"/> sources as one scalar or vector of <paramref name="type"/>. The vector type is named after the
            /// components are read. Constant vectors (offsets) are ConstantComposite.
            /// </summary>
            public SpvId Vector(AggregateType type, int count, bool constant = false)
            {
                if (count <= 1)
                {
                    return Read(type);
                }

                SpvId[] components = new SpvId[count];

                for (int i = 0; i < count; i++)
                {
                    components[i] = Read(type);
                }

                SpvId vectorType = e.TypeVector(e.TypeOf(type), count);
                return constant ? e.ConstantComposite(vectorType, components) : e.CompositeConstruct(vectorType, components);
            }
        }

        // ---- sampled textures -------------------------------------------------------------------------------------------------

        /// <summary>The sampled image an operation uses: indexed elements are NonUniform, separate textures are combined here.</summary>
        private static SpvId SampledImage(Emitter e, AstTextureOperation op, SamplerBinding texture, Sources src)
        {
            SpvId image = texture.Variable;

            if (texture.IsArray)
            {
                image = e.AccessChain(texture.ElementPointerType, image, src.Read(AggregateType.S32));
                e.MarkNonUniform(image);
            }

            if (!op.IsSeparate)
            {
                image = e.Load(texture.SampledImageType, image);
                if (texture.IsArray)
                {
                    e.MarkNonUniform(image);
                }

                return image;
            }

            image = e.Load(texture.ImageType, image);
            if (texture.IsArray)
            {
                e.MarkNonUniform(image);
            }

            SamplerBinding samplerBinding = e.Samplers[op.GetSamplerSetAndBinding()];
            SpvId sampler = samplerBinding.Variable;

            if (samplerBinding.IsArray)
            {
                sampler = e.AccessChain(samplerBinding.ElementPointerType, sampler, src.Read(AggregateType.S32));
                e.MarkNonUniform(sampler);
            }

            sampler = e.Load(samplerBinding.ImageType, sampler);
            if (samplerBinding.IsArray)
            {
                e.MarkNonUniform(sampler);
            }

            image = e.SampledImage(texture.SampledImageType, image, sampler);
            if (texture.IsArray || samplerBinding.IsArray)
            {
                e.MarkNonUniform(image);
            }

            return image;
        }

        /// <summary>The components a texture operation keeps (its write mask): a shuffle for several, an extract for one.</summary>
        private static SpvId Swizzle(Emitter e, SpvId vector, AggregateType resultType, int mask)
        {
            if ((resultType & AggregateType.ElementCountMask) == 0)
            {
                return e.CompositeExtract(e.TypeOf(resultType), vector, (LiteralInteger)BitOperations.TrailingZeroCount(mask));
            }

            LiteralInteger[] components = new LiteralInteger[BitOperations.PopCount((uint)mask)];
            int n = 0;

            for (int i = 0; i < 4; i++)
            {
                if ((mask & (1 << i)) != 0)
                {
                    components[n++] = i;
                }
            }

            return e.VectorShuffle(e.TypeOf(resultType), vector, vector, components);
        }

        public static Value Sample(Emitter e, AstTextureOperation op)
        {
            bool isGather = (op.Flags & TextureFlags.Gather) != 0;
            bool hasDerivatives = (op.Flags & TextureFlags.Derivatives) != 0;
            bool intCoords = (op.Flags & TextureFlags.IntCoords) != 0;
            bool hasLodBias = (op.Flags & TextureFlags.LodBias) != 0;
            bool hasLodLevel = (op.Flags & TextureFlags.LodLevel) != 0;
            bool hasOffset = (op.Flags & TextureFlags.Offset) != 0;
            bool hasOffsets = (op.Flags & TextureFlags.Offsets) != 0;

            bool isArray = (op.Type & SamplerType.Array) != 0;
            bool isMultisample = (op.Type & SamplerType.Multisample) != 0;
            bool isShadow = (op.Type & SamplerType.Shadow) != 0;

            Sources src = new(e, op);
            SamplerBinding texture = e.Samplers[op.GetTextureSetAndBinding()];
            SpvId image = SampledImage(e, op, texture, src);

            int dimensions = op.Type.Dimensions;
            AggregateType coordType = intCoords ? AggregateType.S32 : AggregateType.FP32;

            // Coordinates; the array layer comes last and is an integer source, converted for float coordinates.
            SpvId coords;
            int coordCount = dimensions + (isArray ? 1 : 0);

            if (coordCount > 1)
            {
                SpvId[] components = new SpvId[coordCount];

                for (int i = 0; i < coordCount; i++)
                {
                    if (isArray && i == dimensions)
                    {
                        components[i] = src.Read(AggregateType.S32);

                        if (!intCoords)
                        {
                            components[i] = e.ConvertSToF(e.F32(), components[i]);
                        }
                    }
                    else
                    {
                        components[i] = src.Read(coordType);
                    }
                }

                coords = e.CompositeConstruct(e.TypeVector(intCoords ? e.S32() : e.F32(), coordCount), components);
            }
            else
            {
                coords = src.Read(coordType);
            }

            SpvId depthRef = isShadow ? src.Read(AggregateType.FP32) : null;

            SpvId dPdx = null;
            SpvId dPdy = null;

            if (hasDerivatives)
            {
                dPdx = src.Vector(AggregateType.FP32, dimensions);
                dPdy = src.Vector(AggregateType.FP32, dimensions);
            }

            SpvId sample = null;
            SpvId lod = null;

            if (isMultisample)
            {
                sample = src.Read(AggregateType.S32);
            }
            else if (hasLodLevel)
            {
                lod = src.Read(coordType);
            }

            SpvId[] offsets = null;

            if (hasOffset)
            {
                offsets = [src.Vector(AggregateType.S32, dimensions, constant: true)];
            }
            else if (hasOffsets)
            {
                offsets =
                [
                    src.Vector(AggregateType.S32, dimensions, constant: true),
                    src.Vector(AggregateType.S32, dimensions, constant: true),
                    src.Vector(AggregateType.S32, dimensions, constant: true),
                    src.Vector(AggregateType.S32, dimensions, constant: true),
                ];
            }

            SpvId lodBias = hasLodBias ? src.Read(AggregateType.FP32) : null;

            // Implicit LOD exists only in fragment shaders: elsewhere the bias (or 0) becomes an explicit LOD.
            if (!isGather && !intCoords && !isMultisample && !hasLodLevel && !hasDerivatives && e.Definitions.Stage != ShaderStage.Fragment)
            {
                lod = lodBias ?? e.Constant(e.F32(), 0f);
                lodBias = null;
                hasLodBias = false;
                hasLodLevel = true;
            }

            // Gathers name the component, except on depth textures.
            SpvId component = isGather && !isShadow ? src.Read(AggregateType.S32) : null;

            ImageOperandsMask mask = ImageOperandsMask.MaskNone;
            List<SpvId> operands = new();

            if (hasLodBias)
            {
                mask |= ImageOperandsMask.Bias;
                operands.Add(lodBias);
            }

            if (!isMultisample && hasLodLevel)
            {
                mask |= ImageOperandsMask.Lod;
                operands.Add(lod);
            }

            if (hasDerivatives)
            {
                mask |= ImageOperandsMask.Grad;
                operands.Add(dPdx);
                operands.Add(dPdy);
            }

            if (hasOffset)
            {
                mask |= ImageOperandsMask.ConstOffset;
                operands.Add(offsets[0]);
            }
            else if (hasOffsets)
            {
                mask |= ImageOperandsMask.ConstOffsets;
                SpvId arrayType = e.TypeArray(e.TypeVector(e.S32(), 2), e.Constant(e.U32(), 4));
                operands.Add(e.ConstantComposite(arrayType, offsets[0], offsets[1], offsets[2], offsets[3]));
            }

            if (isMultisample)
            {
                mask |= ImageOperandsMask.Sample;
                operands.Add(sample);
            }

            bool vectorResult = isGather || !isShadow;
            SpvId resultType = vectorResult ? e.TypeVector(e.F32(), 4) : e.F32();

            SpvId[] ops = operands.ToArray();
            SpvId result;

            if (intCoords)
            {
                result = e.ImageFetch(resultType, e.Image(texture.ImageType, image), coords, mask, ops);
            }
            else if (isGather)
            {
                result = isShadow
                    ? e.ImageDrefGather(resultType, image, coords, depthRef, mask, ops)
                    : e.ImageGather(resultType, image, coords, component, mask, ops);
            }
            else if (isShadow)
            {
                result = hasLodLevel
                    ? e.ImageSampleDrefExplicitLod(resultType, image, coords, depthRef, mask, ops)
                    : e.ImageSampleDrefImplicitLod(resultType, image, coords, depthRef, mask, ops);
            }
            else if (hasDerivatives || hasLodLevel)
            {
                result = e.ImageSampleExplicitLod(resultType, image, coords, mask, ops);
            }
            else
            {
                result = e.ImageSampleImplicitLod(resultType, image, coords, mask, ops);
            }

            if (!vectorResult)
            {
                return new Value(AggregateType.FP32, result);
            }

            AggregateType swizzledType = op.GetVectorType(AggregateType.FP32);
            return new Value(swizzledType, Swizzle(e, result, swizzledType, op.Index));
        }

        public static Value QueryLod(Emitter e, AstTextureOperation op)
        {
            Sources src = new(e, op);
            SpvId image = SampledImage(e, op, e.Samplers[op.GetTextureSetAndBinding()], src);
            SpvId coords = src.Vector(AggregateType.FP32, op.Type.Dimensions);

            SpvId lods = e.ImageQueryLod(e.TypeVector(e.F32(), 2), image, coords);
            return new Value(AggregateType.FP32, e.CompositeExtract(e.F32(), lods, (LiteralInteger)op.Index));
        }

        public static Value QuerySamples(Emitter e, AstTextureOperation op)
        {
            SamplerBinding texture = e.Samplers[op.GetTextureSetAndBinding()];
            SpvId image = e.Image(texture.ImageType, SampledImage(e, op, texture, new Sources(e, op)));

            return new Value(AggregateType.S32, e.ImageQuerySamples(e.S32(), image));
        }

        /// <summary>Index 0-2: one size component (LOD from the next source where the texture has mips); index 3: the mip count.</summary>
        public static Value QuerySize(Emitter e, AstTextureOperation op)
        {
            Sources src = new(e, op);
            SamplerBinding texture = e.Samplers[op.GetTextureSetAndBinding()];
            SpvId image = e.Image(texture.ImageType, SampledImage(e, op, texture, src));

            if (op.Index == 3)
            {
                return new Value(AggregateType.S32, e.ImageQueryLevels(e.S32(), image));
            }

            SamplerType type = texture.Type;
            bool hasLod = !type.HasFlag(SamplerType.Multisample) && type != SamplerType.TextureBuffer;
            int dimensions = ((type & SamplerType.Mask) == SamplerType.TextureCube ? 2 : type.Dimensions) + (type.HasFlag(SamplerType.Array) ? 1 : 0);

            SpvId resultType = dimensions == 1 ? e.S32() : e.TypeVector(e.S32(), dimensions);
            SpvId size = hasLod
                ? e.ImageQuerySizeLod(resultType, image, e.S32(op.GetSource(src.Next)))
                : e.ImageQuerySize(resultType, image);

            return new Value(AggregateType.S32, dimensions == 1 ? size : e.CompositeExtract(e.S32(), size, op.Index));
        }

        // ---- storage images ---------------------------------------------------------------------------------------------------

        /// <summary>The image of a load or store (loaded from the binding; indexed elements are NonUniform).</summary>
        private static SpvId StorageImage(Emitter e, ImageBinding binding, Sources src)
        {
            SpvId image = binding.Variable;

            if (binding.IsArray)
            {
                image = e.AccessChain(binding.ElementPointerType, image, src.Read(AggregateType.S32));
                e.MarkNonUniform(image);
            }

            image = e.Load(binding.ImageType, image);
            if (binding.IsArray)
            {
                e.MarkNonUniform(image);
            }

            return image;
        }

        private static int ImageCoordCount(AstTextureOperation op) => op.Type.Dimensions + ((op.Type & SamplerType.Array) != 0 ? 1 : 0);

        public static Value ImageLoad(Emitter e, AstTextureOperation op)
        {
            AggregateType componentType = op.Format.GetComponentType();
            Sources src = new(e, op);
            SpvId image = StorageImage(e, e.Images[op.GetTextureSetAndBinding()], src);
            SpvId coords = src.Vector(AggregateType.S32, ImageCoordCount(op));

            SpvId component = e.TypeOf(componentType);
            AggregateType swizzledType = op.GetVectorType(componentType);
            SpvId texel = e.ImageRead(e.TypeVector(component, 4), image, coords, ImageOperandsMask.MaskNone);

            // The result's IR type stays the component type, as the IR expects (also for several components).
            return new Value(componentType, Swizzle(e, texel, swizzledType, op.Index));
        }

        public static Value ImageStore(Emitter e, AstTextureOperation op)
        {
            Sources src = new(e, op);
            SpvId image = StorageImage(e, e.Images[op.GetTextureSetAndBinding()], src);
            SpvId coords = src.Vector(AggregateType.S32, ImageCoordCount(op));

            AggregateType componentType = op.Format.GetComponentType();
            SpvId[] texel = new SpvId[4];

            // Missing components are zero.
            for (int i = 0; i < 4; i++)
            {
                texel[i] = src.Next < op.SourcesCount ? src.Read(componentType) : componentType switch
                {
                    AggregateType.S32 => e.Constant(e.S32(), 0),
                    AggregateType.U32 => e.Constant(e.U32(), 0u),
                    _ => e.Constant(e.F32(), 0f),
                };
            }

            e.ImageWrite(image, coords, e.CompositeConstruct(e.TypeVector(e.TypeOf(componentType), 4), texel), ImageOperandsMask.MaskNone);
            return Value.None;
        }

        public static Value ImageAtomic(Emitter e, AstTextureOperation op)
        {
            AggregateType componentType = op.Format.GetComponentType();
            Sources src = new(e, op);
            ImageBinding binding = e.Images[op.GetTextureSetAndBinding()];
            SpvId image = binding.Variable;

            SpvId resultType = e.TypeOf(componentType);
            SpvId texelPointerType = e.TypePointer(StorageClass.Image, resultType);

            if (binding.IsArray)
            {
                // As in the code this replaced, the array element is reached with the texel pointer type.
                image = e.AccessChain(texelPointerType, image, src.Read(AggregateType.S32));
                e.MarkNonUniform(image);
            }

            SpvId coords = src.Vector(AggregateType.S32, ImageCoordCount(op));
            SpvId value = src.Read(componentType);

            SpvId pointer = e.ImageTexelPointer(texelPointerType, image, coords, e.Constant(e.U32(), 0));
            SpvId scope = e.Constant(e.U32(), 1);
            SpvId semantics = e.Constant(e.U32(), 0);
            bool signed = componentType == AggregateType.S32;

            SpvId result = (op.Flags & TextureFlags.AtomicMask) switch
            {
                TextureFlags.Add => e.AtomicIAdd(resultType, pointer, scope, semantics, value),
                TextureFlags.Minimum => signed
                    ? e.AtomicSMin(resultType, pointer, scope, semantics, value)
                    : e.AtomicUMin(resultType, pointer, scope, semantics, value),
                TextureFlags.Maximum => signed
                    ? e.AtomicSMax(resultType, pointer, scope, semantics, value)
                    : e.AtomicUMax(resultType, pointer, scope, semantics, value),
                TextureFlags.Increment => e.AtomicIIncrement(resultType, pointer, scope, semantics),
                TextureFlags.Decrement => e.AtomicIDecrement(resultType, pointer, scope, semantics),
                TextureFlags.BitwiseAnd => e.AtomicAnd(resultType, pointer, scope, semantics, value),
                TextureFlags.BitwiseOr => e.AtomicOr(resultType, pointer, scope, semantics, value),
                TextureFlags.BitwiseXor => e.AtomicXor(resultType, pointer, scope, semantics, value),
                TextureFlags.Swap => e.AtomicExchange(resultType, pointer, scope, semantics, value),
                TextureFlags.CAS => e.AtomicCompareExchange(resultType, pointer, scope, semantics, semantics, src.Read(componentType), value),
                _ => e.AtomicIAdd(resultType, pointer, scope, semantics, value),
            };

            return new Value(componentType, result);
        }
    }
}
