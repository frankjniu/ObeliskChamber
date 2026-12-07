// Texture operation fix-ups for the host and the render scale, run on every texture operation. In order:
// - texel fetches and image loads of a 2D texture get their integer coordinates scaled by the render scale (helper call), and
//   size queries get the scale taken out of their results, where the stage supports render scaling;
// - samples with non-normalized coordinates (sampler state) get them divided by the texture size;
// - gathers get a small coordinate bias on hosts whose gather picks the wrong texel right between two texels;
// - texture offsets the host can't take (non-constant offsets, or the four-offset gather) are added to the coordinates
//   instead, gathers with four offsets becoming one gather per component;
// - buffer texture reads of SNORM formats on hosts without SNORM buffer views are read as SINT and normalized.
//
// Derived from Ryujinx's Translation/Transforms/TexturePass (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results, including our former ampere-bindless-offsets change (operations made from a pool-indexed texture keep its separate
// sampler binding and index source). Same results needs the same order of every inserted operation, every new source and
// every ResourceManager and helper registration.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;
using System.Linq;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    class TexturePass : ITransformPass
    {
        public static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures)
        {
            return true;
        }

        public static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node)
        {
            if (node.Value is not TextureOperation texOp)
            {
                return node;
            }

            HelperFunctionManager hfm = context.Hfm;
            ResourceManager resources = context.ResourceManager;
            IGpuAccessor gpu = context.GpuAccessor;

            ScaleTexelFetchCoords(hfm, node, resources, context.Stage);
            UnscaleSizeQuery(hfm, node, resources, context.Stage);

            if (texOp.Inst != IrOp.TextureSample)
            {
                return node;
            }

            NormalizeCoords(hfm, node, resources, gpu, context.Stage);
            AddGatherBias(node, resources, gpu);
            node = EmulateOffsets(node, resources, gpu, context.Stage);

            // texOp is still the original operation here, even when the offsets were moved into a new one at node.
            if (texOp.Type == SamplerType.TextureBuffer && !gpu.QueryHostSupportsSnormBufferTextureFormat())
            {
                node = NormalizeSnormBufferRead(node, resources, gpu);
            }

            return node;
        }

        private static bool IsBindless(TextureOperation texOp) => (texOp.Flags & TextureFlags.Bindless) != 0;

        // Render scaling applies to plain 2D textures only.
        private static bool CanScale(SamplerType type) => (type & SamplerType.Mask) == SamplerType.Texture2D;

        // Coordinates to normalize: cube maps take the face coordinates only.
        private static int NormalizedCoordsCount(SamplerType type)
        {
            return (type & SamplerType.Mask) == SamplerType.TextureCube ? 2 : type.Dimensions;
        }

        private static void ScaleTexelFetchCoords(HelperFunctionManager hfm, LinkedListNode<INode> node, ResourceManager resources, ShaderStage stage)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            bool isBindless = IsBindless(texOp);
            bool intCoords = (texOp.Flags & TextureFlags.IntCoords) != 0;

            // Only image loads are scaled; images that are written are not supported for scaling.
            bool isImage = texOp.Inst == IrOp.ImageLoad;
            bool isIndexed = resources.IsArrayOfTexturesOrImages(texOp.Binding, isImage);

            bool isFetch = (texOp.Inst == IrOp.TextureSample || isImage) && (intCoords || isImage);

            if (!isFetch || isBindless || isIndexed || !stage.SupportsRenderScale || !CanScale(texOp.Type))
            {
                return;
            }

            int functionId = hfm.GetOrCreateFunctionId(HelperFunctionName.TexelFetchScale);

            // The scale table has the textures first, then the images.
            int scaleIndex = isImage
                ? resources.GetTextureDescriptors(includeArrays: false).Length + resources.FindImageDescriptorIndex(texOp.Binding)
                : resources.FindTextureDescriptorIndex(texOp.Binding);

            int coordsIndex = isBindless ? 1 : 0;

            for (int index = 0; index < texOp.Type.Dimensions; index++)
            {
                Operand scaled = Local();
                Operand coord = texOp.GetSource(coordsIndex + index);

                // The fragment version also takes the coordinate's axis.
                Operand[] callArgs = stage == ShaderStage.Fragment
                    ? [Const(functionId), coord, Const(scaleIndex), Const(index)]
                    : [Const(functionId), coord, Const(scaleIndex)];

                node.List.AddBefore(node, new Operation(IrOp.Call, 0, scaled, callArgs));

                texOp.SetSource(coordsIndex + index, scaled);
            }
        }

        private static void UnscaleSizeQuery(HelperFunctionManager hfm, LinkedListNode<INode> node, ResourceManager resources, ShaderStage stage)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            bool isBindless = IsBindless(texOp);
            bool isIndexed = resources.IsArrayOfTexturesOrImages(texOp.Binding, isImage: false);

            // Index 0 and 1 are width and height.
            if (texOp.Inst != IrOp.TextureQuerySize ||
                texOp.Index >= 2 ||
                isBindless ||
                isIndexed ||
                !stage.SupportsRenderScale ||
                !CanScale(texOp.Type))
            {
                return;
            }

            int functionId = hfm.GetOrCreateFunctionId(HelperFunctionName.TextureSizeUnscale);
            int scaleIndex = resources.FindTextureDescriptorIndex(texOp.Binding);

            for (int index = texOp.DestsCount - 1; index >= 0; index--)
            {
                Operand size = texOp.GetDest(index);
                Operand unscaled = Local();

                // Uses move to the unscaled value before the call goes in, since the call also reads the original size.
                foreach (INode use in size.UseOps)
                {
                    for (int srcIndex = 0; srcIndex < use.SourcesCount; srcIndex++)
                    {
                        if (use.GetSource(srcIndex) == size)
                        {
                            use.SetSource(srcIndex, unscaled);
                        }
                    }
                }

                Operand[] callArgs = [Const(functionId), size, Const(scaleIndex)];

                node.List.AddAfter(node, new Operation(IrOp.Call, 0, unscaled, callArgs));
            }
        }

        // Non-normalized coordinates are in [0, size); the host samples in [0, 1): divide by the size of level 0.
        private static void NormalizeCoords(HelperFunctionManager hfm, LinkedListNode<INode> node, ResourceManager resources, IGpuAccessor gpu, ShaderStage stage)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            bool isBindless = IsBindless(texOp);
            bool isIndexed = resources.IsArrayOfTexturesOrImages(texOp.Binding, isImage: false);

            // The sampler state is only known for a texture bound through a constant-buffer handle.
            if (isBindless || isIndexed || !resources.TryGetCbufSlotAndHandleForTexture(texOp.Binding, out int cbufSlot, out int handle))
            {
                return;
            }

            bool intCoords = (texOp.Flags & TextureFlags.IntCoords) != 0;

            if (gpu.QueryTextureCoordNormalized(handle, cbufSlot) || intCoords)
            {
                return;
            }

            for (int index = 0; index < NormalizedCoordsCount(texOp.Type); index++)
            {
                Operand size = Local();

                LinkedListNode<INode> sizeNode = node.List.AddBefore(node, new TextureOperation(
                    IrOp.TextureQuerySize,
                    texOp.Type,
                    texOp.Format,
                    texOp.Flags,
                    texOp.Set,
                    texOp.Binding,
                    index,
                    [size],
                    [Const(0)]));

                resources.SetUsageFlagsForTextureQuery(texOp.Binding, texOp.Type);

                Operand coord = texOp.GetSource(index);
                Operand normalized = Local();

                node.List.AddBefore(node, new Operation(IrOp.FP32 | IrOp.Divide, normalized, coord, IntToFloat(node, size)));

                texOp.SetSource(index, normalized);

                // The new query reads the scaled size like any other.
                UnscaleSizeQuery(hfm, sizeNode, resources, stage);
            }
        }

        // Gathers: add 1 / (size * 2^(precision + 1)) to each coordinate, the smallest step that moves a coordinate sitting
        // exactly between two texels onto the right one at the host's sub-texel precision.
        private static void AddGatherBias(LinkedListNode<INode> node, ResourceManager resources, IGpuAccessor gpu)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            bool isBindless = IsBindless(texOp);
            bool isGather = (texOp.Flags & TextureFlags.Gather) != 0;

            int precision = gpu.QueryHostGatherBiasPrecision();

            if (!isGather || precision == 0)
            {
                return;
            }

            bool isIndexed = resources.IsArrayOfTexturesOrImages(texOp.Binding, isImage: false);
            bool hasHandle = isBindless || isIndexed;

            int coordsIndex = hasHandle ? 1 : 0;

            for (int index = 0; index < NormalizedCoordsCount(texOp.Type); index++)
            {
                Operand size = Local();
                Operand scaledSize = Local();
                Operand bias = Local();

                Operand[] sizeSources = hasHandle ? [texOp.GetSource(0), Const(0)] : [Const(0)];

                node.List.AddBefore(node, new TextureOperation(
                    IrOp.TextureQuerySize,
                    texOp.Type,
                    texOp.Format,
                    texOp.Flags,
                    texOp.Set,
                    texOp.Binding,
                    index,
                    [size],
                    sizeSources));

                node.List.AddBefore(node, new Operation(
                    IrOp.FP32 | IrOp.Multiply,
                    scaledSize,
                    IntToFloat(node, size),
                    ConstF((float)(1 << (precision + 1)))));
                node.List.AddBefore(node, new Operation(IrOp.FP32 | IrOp.Divide, bias, ConstF(1f), scaledSize));

                Operand coord = texOp.GetSource(coordsIndex + index);
                Operand biased = Local();

                node.List.AddBefore(node, new Operation(IrOp.FP32 | IrOp.Add, biased, coord, bias));

                texOp.SetSource(coordsIndex + index, biased);
            }
        }

        // Offsets the host can't take go into the coordinates: integer coordinates get them added; normalized ones get
        // offset / size (size of the level the sample would use, from a LOD query in fragment shaders, level 0 elsewhere;
        // level 0 for gathers). A gather with four offsets becomes one single-component gather per component it returns.
        // The operation is replaced by a new one without offsets; returns its node (the last new gather in the four-offset case).
        private static LinkedListNode<INode> EmulateOffsets(LinkedListNode<INode> node, ResourceManager resources, IGpuAccessor gpu, ShaderStage stage)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            bool hasOffset = (texOp.Flags & TextureFlags.Offset) != 0;
            bool hasOffsets = (texOp.Flags & TextureFlags.Offsets) != 0;

            // The queries are asked only when they matter, as before.
            bool emulateFourOffsets = hasOffsets && !gpu.QueryHostSupportsTextureGatherOffsets();

            bool mayNeedEmulation = emulateFourOffsets || ((hasOffset || hasOffsets) && !gpu.QueryHostSupportsNonConstantTextureOffset());

            bool isBindless = IsBindless(texOp);

            if (!mayNeedEmulation)
            {
                return node;
            }

            bool isGather = (texOp.Flags & TextureFlags.Gather) != 0;
            bool hasDerivatives = (texOp.Flags & TextureFlags.Derivatives) != 0;
            bool intCoords = (texOp.Flags & TextureFlags.IntCoords) != 0;
            bool hasLodBias = (texOp.Flags & TextureFlags.LodBias) != 0;
            bool hasLodLevel = (texOp.Flags & TextureFlags.LodLevel) != 0;

            bool isArray = (texOp.Type & SamplerType.Array) != 0;
            bool isMultisample = (texOp.Type & SamplerType.Multisample) != 0;
            bool isShadow = (texOp.Type & SamplerType.Shadow) != 0;

            int coordsCount = texOp.Type.Dimensions;

            int offsetsCount = hasOffsets ? coordsCount * 4 : hasOffset ? coordsCount : 0;

            bool isIndexed = resources.IsArrayOfTexturesOrImages(texOp.Binding, isImage: false);
            bool hasHandle = isBindless || isIndexed;

            // Source layout: [handle] [sampler index] coords [array] [depth ref] [derivatives] [lod or sample] offsets
            // [lod bias] [gather component]. The sampler index is our Ampere front end's: a pool-indexed texture with a
            // separate sampler has it as a second leading source.
            int samplerSources = texOp.SamplerBinding >= 0 ? 1 : 0;
            int leadingCount = (hasHandle ? 1 : 0) + samplerSources;

            // (Allocated before anything is read, as before: a malformed operation fails the same way.)
            Operand[] offsets = new Operand[offsetsCount];
            Operand[] sources = new Operand[texOp.SourcesCount - offsetsCount];

            // A LOD query takes the leading sources and the coordinates.
            Operand[] lodSources = new Operand[leadingCount + coordsCount];

            for (int index = 0; index < lodSources.Length; index++)
            {
                lodSources[index] = texOp.GetSource(index);
            }

            int beforeOffsets = leadingCount + coordsCount +
                (isArray ? 1 : 0) +
                (isShadow ? 1 : 0) +
                (hasDerivatives ? coordsCount * 2 : 0) +
                (isMultisample || hasLodLevel ? 1 : 0);

            int srcIndex = 0;
            int dstIndex = 0;

            while (dstIndex < beforeOffsets)
            {
                sources[dstIndex++] = texOp.GetSource(srcIndex++);
            }

            bool allOffsetsConstant = true;

            for (int index = 0; index < offsetsCount; index++)
            {
                Operand offset = texOp.GetSource(srcIndex++);

                allOffsetsConstant &= offset.Type == OperandType.Constant;

                offsets[index] = offset;
            }

            // Constant offsets the host takes as they are.
            if (!emulateFourOffsets && allOffsetsConstant)
            {
                return node;
            }

            if (hasLodBias)
            {
                sources[dstIndex++] = texOp.GetSource(srcIndex++);
            }

            if (isGather && !isShadow)
            {
                sources[dstIndex++] = texOp.GetSource(srcIndex++);
            }

            int coordsIndex = leadingCount;

            Operand[] dests = new Operand[texOp.DestsCount];

            for (int i = 0; i < texOp.DestsCount; i++)
            {
                dests[i] = texOp.GetDest(i);
            }

            Operand handle = hasHandle ? sources[0] : null;
            Operand samplerIndex = samplerSources != 0 ? sources[1] : null;

            TextureFlags flagsWithoutOffsets = texOp.Flags & ~(TextureFlags.Offset | TextureFlags.Offsets);

            LinkedListNode<INode> oldNode = node;

            if (isGather && !isShadow && hasOffsets)
            {
                Operand[] newSources = new Operand[sources.Length];

                sources.CopyTo(newSources, 0);

                Operand[] sizes = InsertBaseLevelSize(node, texOp, handle, coordsCount, samplerIndex);

                int destIndex = 0;

                for (int component = 0; component < 4; component++)
                {
                    if (((texOp.Index >> component) & 1) == 0)
                    {
                        continue;
                    }

                    for (int index = 0; index < coordsCount; index++)
                    {
                        newSources[coordsIndex + index] = AddTexelOffset(
                            node,
                            sources[coordsIndex + index],
                            offsets[index + component * coordsCount],
                            sizes[index]);
                    }

                    TextureOperation gather = new(
                        IrOp.TextureSample,
                        texOp.Type,
                        texOp.Format,
                        flagsWithoutOffsets,
                        texOp.Set,
                        texOp.Binding,
                        1 << 3, // W component: the texel at i=0, j=0, which is the one the offset moved
                        [dests[destIndex++]],
                        newSources);

                    node = node.List.AddBefore(node, WithSampler(gather, texOp));
                }
            }
            else
            {
                if (intCoords)
                {
                    for (int index = 0; index < coordsCount; index++)
                    {
                        Operand coord = sources[coordsIndex + index];
                        Operand moved = Local();

                        node.List.AddBefore(node, new Operation(IrOp.Add, moved, coord, offsets[index]));

                        sources[coordsIndex + index] = moved;
                    }
                }
                else
                {
                    Operand[] sizes = isGather
                        ? InsertBaseLevelSize(node, texOp, handle, coordsCount, samplerIndex)
                        : InsertSampledLevelSize(node, texOp, lodSources, handle, coordsCount, stage, samplerIndex);

                    for (int index = 0; index < coordsCount; index++)
                    {
                        sources[coordsIndex + index] = AddTexelOffset(node, sources[coordsIndex + index], offsets[index], sizes[index]);
                    }
                }

                TextureOperation sample = new(
                    IrOp.TextureSample,
                    texOp.Type,
                    texOp.Format,
                    flagsWithoutOffsets,
                    texOp.Set,
                    texOp.Binding,
                    texOp.Index,
                    dests,
                    sources);

                node = node.List.AddBefore(node, WithSampler(sample, texOp));
            }

            node.List.Remove(oldNode);

            for (int index = 0; index < texOp.SourcesCount; index++)
            {
                texOp.SetSource(index, null);
            }

            return node;
        }

        // coord + float(offset) / float(size), inserted before node; returns the new coordinate.
        private static Operand AddTexelOffset(LinkedListNode<INode> node, Operand coord, Operand intOffset, Operand size)
        {
            Operand offset = Local();

            node.List.AddBefore(node, new Operation(
                IrOp.FP32 | IrOp.Divide,
                offset,
                IntToFloat(node, intOffset),
                IntToFloat(node, size)));

            Operand moved = Local();

            node.List.AddBefore(node, new Operation(IrOp.FP32 | IrOp.Add, moved, coord, offset));

            return moved;
        }

        // Ampere front end: operations made from a pool-indexed texture keep its separate sampler (binding, and index source).
        private static TextureOperation WithSampler(TextureOperation op, TextureOperation from)
        {
            if (from.SamplerBinding >= 0)
            {
                op.TurnIntoArray(new SetBindingPair(from.Set, from.Binding), new SetBindingPair(from.SamplerSet, from.SamplerBinding));
            }

            return op;
        }

        // Size queries' leading sources: the handle (and sampler index) of a bindless or indexed texture, then the level.
        private static Operand[] SizeQuerySources(Operand handle, Operand samplerIndex, Operand level)
        {
            if (handle == null)
            {
                return [level];
            }

            return samplerIndex != null ? [handle, samplerIndex, level] : [handle, level];
        }

        private static Operand InsertSizeQuery(LinkedListNode<INode> node, TextureOperation texOp, int dimension, Operand[] sources)
        {
            Operand size = Local();

            node.List.AddBefore(node, WithSampler(new TextureOperation(
                IrOp.TextureQuerySize,
                texOp.Type,
                texOp.Format,
                texOp.Flags,
                texOp.Set,
                texOp.Binding,
                dimension,
                [size],
                sources), texOp));

            return size;
        }

        // The size of level 0 in each dimension.
        private static Operand[] InsertBaseLevelSize(
            LinkedListNode<INode> node,
            TextureOperation texOp,
            Operand handle,
            int coordsCount,
            Operand samplerIndex)
        {
            Operand[] sizes = new Operand[coordsCount];

            for (int index = 0; index < coordsCount; index++)
            {
                sizes[index] = InsertSizeQuery(node, texOp, index, SizeQuerySources(handle, samplerIndex, Const(0)));
            }

            return sizes;
        }

        // The size of the level the sample would use: from a LOD query in fragment shaders, level 0 in other stages.
        private static Operand[] InsertSampledLevelSize(
            LinkedListNode<INode> node,
            TextureOperation texOp,
            Operand[] lodSources,
            Operand handle,
            int coordsCount,
            ShaderStage stage,
            Operand samplerIndex)
        {
            Operand[] sizes = new Operand[coordsCount];

            Operand lod;

            if (stage == ShaderStage.Fragment)
            {
                lod = Local();

                node.List.AddBefore(node, WithSampler(new TextureOperation(
                    IrOp.Lod,
                    texOp.Type,
                    texOp.Format,
                    texOp.Flags,
                    texOp.Set,
                    texOp.Binding,
                    0,
                    [lod],
                    lodSources), texOp));
            }
            else
            {
                lod = Const(0);
            }

            for (int index = 0; index < coordsCount; index++)
            {
                // One conversion per dimension, as before.
                sizes[index] = InsertSizeQuery(node, texOp, index, SizeQuerySources(handle, samplerIndex, FloatToInt(node, lod)));
            }

            return sizes;
        }

        // Hosts without SNORM buffer views read those formats as SINT: scale the read back to [-1, 1].
        private static LinkedListNode<INode> NormalizeSnormBufferRead(LinkedListNode<INode> node, ResourceManager resources, IGpuAccessor gpu)
        {
            TextureOperation texOp = (TextureOperation)node.Value;

            // A bindless texture's format is not known offline.
            if (texOp.Flags.HasFlag(TextureFlags.Bindless) || !resources.TryGetCbufSlotAndHandleForTexture(texOp.Binding, out int cbufSlot, out int handle))
            {
                return node;
            }

            int maxPositive = gpu.QueryTextureFormat(handle, cbufSlot) switch
            {
                TextureFormat.R8Snorm or TextureFormat.R8G8Snorm or TextureFormat.R8G8B8A8Snorm => sbyte.MaxValue,
                TextureFormat.R16Snorm or TextureFormat.R16G16Snorm or TextureFormat.R16G16B16A16Snorm => short.MaxValue,
                _ => 0,
            };

            if (maxPositive == 0)
            {
                return node;
            }

            for (int i = 0; i < texOp.DestsCount; i++)
            {
                Operand dest = texOp.GetDest(i);

                // The uses as they are before the conversion below adds its own.
                INode[] uses = dest.UseOps.ToArray();

                Operation toFloat = new(IrOp.ConvertS32ToFP32, Local(), dest);
                Operation normalized = new(IrOp.FP32 | IrOp.Multiply, Local(), toFloat.Dest, ConstF(1f / maxPositive));

                node = node.List.AddAfter(node, toFloat);
                node = node.List.AddAfter(node, normalized);

                foreach (INode use in uses)
                {
                    if (use is not Operation op)
                    {
                        continue;
                    }

                    for (int index = 0; index < op.SourcesCount; index++)
                    {
                        if (op.GetSource(index) == dest)
                        {
                            op.SetSource(index, normalized.Dest);
                        }
                    }
                }
            }

            return node;
        }

        private static Operand IntToFloat(LinkedListNode<INode> node, Operand value)
        {
            Operand result = Local();

            node.List.AddBefore(node, new Operation(IrOp.ConvertS32ToFP32, result, value));

            return result;
        }

        private static Operand FloatToInt(LinkedListNode<INode> node, Operand value)
        {
            Operand result = Local();

            node.List.AddBefore(node, new Operation(IrOp.ConvertFP32ToS32, result, value));

            return result;
        }
    }
}
