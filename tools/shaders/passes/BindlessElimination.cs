// Bindless elimination: a texture or image access whose handle is a value (not a bound slot) becomes an access to a bound
// texture when the handle can be traced to constant-buffer words (the bound texture is then the one at that word), and
// otherwise an index into arrays as large as the texture and sampler pools: texture = handle & 0xfffff, sampler =
// handle >> 20. An access that fits neither is removed and its results read 0.
// Handle patterns traced to constant-buffer words, for samples and texture queries:
// - the handle is a word itself;
// - texture word | sampler word, as (t & 0xfffff) | (s & 0xfff00000), as t | (samplerId << 20), or as t | constant sampler
//   bits (the constant's low 20 bits zero);
// for images, only a handle that is a word itself.
//
// Derived from Ryujinx's Translation/Optimizations/BindlessElimination (MIT, Copyright (c) Ryujinx Team and Contributors) with
// the same results, including our former ampere-bindless-pool change: any handle not traced to a word indexes the pools,
// whatever produced it (Ryujinx allowed only handles loaded from a constant buffer).

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Instructions;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class BindlessElimination
    {
        private const int TextureIdMask = 0xfffff;
        private const int SamplerIdShift = 20;

        public static void RunPass(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor)
        {
            LinkedListNode<INode> next;

            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = next)
            {
                next = node.Next;

                if (node.Value is not TextureOperation texOp || (texOp.Flags & TextureFlags.Bindless) == 0)
                {
                    continue;
                }

                if (TryBindToHandleWords(block, resourceManager, gpuAccessor, texOp) ||
                    TryIndexPools(block, resourceManager, gpuAccessor, texOp, node))
                {
                    continue;
                }

                string typeName = texOp.Inst.IsImage()
                    ? texOp.Type.GetGlslImageTypeName(texOp.Format.GetComponentType())
                    : texOp.Type.GlslTextureTypeName;

                gpuAccessor.Log($"Failed to find handle source for bindless access of type \"{typeName}\".");

                for (int index = 0; index < texOp.DestsCount; index++)
                {
                    block.Operations.AddBefore(node, new Operation(IrOp.Copy, texOp.GetDest(index), Const(0)));
                }

                IrUtil.DeleteNode(node, texOp);
            }
        }

        /// <summary>
        /// Turns the access into one indexed into arrays the size of the texture pool (and sampler pool, unless an image),
        /// with the indices split from the handle and clamped to the arrays. False when the host can't take separate samplers.
        /// </summary>
        private static bool TryIndexPools(
            BasicBlock block,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TextureOperation texOp,
            LinkedListNode<INode> node)
        {
            if (!gpuAccessor.QueryHostSupportsSeparateSampler())
            {
                return false;
            }

            // Ryujinx allowed only handles from a constant buffer here (also through phis); we allow any (see the header).
            Operand handle = texOp.GetSource(0);

            Operand textureId = Local();
            Operand samplerId = Local();
            Operand textureIndex = Local();

            block.Operations.AddBefore(node, new Operation(IrOp.BitwiseAnd, textureId, handle, Const(TextureIdMask)));
            block.Operations.AddBefore(node, new Operation(IrOp.ShiftRightU32, samplerId, handle, Const(SamplerIdShift)));

            int textureCount = Math.Max(BindlessToArray.MinimumArrayLength, gpuAccessor.QueryTextureArrayLengthFromPool());

            block.Operations.AddBefore(node, new Operation(IrOp.MinimumU32, textureIndex, textureId, Const(textureCount - 1)));

            texOp.SetSource(0, textureIndex);

            bool hasSampler = !texOp.Inst.IsImage();

            SetBindingPair textures = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                texOp.Type,
                texOp.Format,
                texOp.Flags & ~TextureFlags.Bindless,
                0,
                TextureHandle.PackOffsets(0, 0, TextureHandleType.Direct),
                textureCount,
                hasSampler);

            if (!hasSampler)
            {
                // (The sampler id computed above goes unused and is removed as dead code.)
                texOp.TurnIntoArray(textures);
                return true;
            }

            Operand samplerIndex = Local();

            int samplerCount = Math.Max(BindlessToArray.MinimumArrayLength, gpuAccessor.QuerySamplerArrayLengthFromPool());

            block.Operations.AddBefore(node, new Operation(IrOp.MinimumU32, samplerIndex, samplerId, Const(samplerCount - 1)));

            texOp.InsertSource(1, samplerIndex);

            SetBindingPair samplers = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                SamplerType.None,
                texOp.Format,
                TextureFlags.None,
                0,
                TextureHandle.PackOffsets(0, 0, TextureHandleType.Direct),
                samplerCount);

            texOp.TurnIntoArray(textures, samplers);
            return true;
        }

        /// <summary>Binds the access to the texture named by the constant-buffer words its handle is made of, when traced.</summary>
        private static bool TryBindToHandleWords(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor, TextureOperation texOp)
        {
            if (texOp.Inst == IrOp.TextureSample || texOp.Inst.IsTextureQuery())
            {
                return TryBindSampledTexture(block, resourceManager, gpuAccessor, texOp);
            }

            if (texOp.Inst.IsImage())
            {
                return TryBindImage(block, resourceManager, gpuAccessor, texOp);
            }

            return false;
        }

        private static bool TryBindSampledTexture(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor, TextureOperation texOp)
        {
            Operand handle = texOp.GetSource(0);

            // Some textureGrad lowerings take the handle through a shuffle; the handle is the shuffled value.
            if (handle.AsgOp is Operation shuffle && shuffle.Inst == IrOp.Shuffle)
            {
                handle = shuffle.GetSource(0);
            }

            handle = IrUtil.FindLastOperation(handle, block);

            // Buffer and 1D share an encoding, and queries may carry no type: once the descriptor is known, ask for its type.
            bool queryType =
                texOp.Type == SamplerType.TextureBuffer ||
                texOp.Inst == IrOp.TextureQuerySamples ||
                texOp.Inst == IrOp.TextureQuerySize;

            if (handle.Type == OperandType.ConstantBuffer)
            {
                Bind(resourceManager, gpuAccessor, texOp, handle.GetCbufOffset(), handle.GetCbufSlot(), queryType, isImage: false);
                return true;
            }

            if (!TryGetDefinition(handle.AsgOp, out Operation combine) || combine.Inst != IrOp.BitwiseOr)
            {
                return false;
            }

            Operand texture = IrUtil.FindLastOperation(combine.GetSource(0), block);
            Operand sampler = IrUtil.FindLastOperation(combine.GetSource(1), block);

            // OR is commutative: a constant goes second.
            if (texture.Type == OperandType.Constant && sampler.Type != OperandType.Constant)
            {
                (texture, sampler) = (sampler, texture);
            }

            TextureHandleType handleType = TextureHandleType.SeparateSamplerHandle;

            if (texture.AsgOp is Operation textureDef)
            {
                if (sampler.AsgOp is Operation samplerDef && textureDef.Inst == IrOp.BitwiseAnd && samplerDef.Inst == IrOp.BitwiseAnd)
                {
                    // (t & 0xfffff) | (s & 0xfff00000), either way round.
                    texture = GetMaskedWord(textureDef, 0xFFFFF);
                    sampler = GetMaskedWord(samplerDef, 0xFFF00000);

                    if (texture == null || sampler == null)
                    {
                        texture = GetMaskedWord(samplerDef, 0xFFFFF);
                        sampler = GetMaskedWord(textureDef, 0xFFF00000);
                    }

                    if (texture == null || sampler == null)
                    {
                        return false;
                    }
                }
                else if (textureDef.Inst == IrOp.ShiftLeft && IsShiftBySamplerIdShift(textureDef))
                {
                    // (samplerId << 20) | t
                    texture = sampler;
                    sampler = textureDef.GetSource(0);
                    handleType = TextureHandleType.SeparateSamplerId;
                }
            }
            else if (sampler.AsgOp is Operation samplerDef && samplerDef.Inst == IrOp.ShiftLeft)
            {
                // t | (samplerId << 20)
                if (IsShiftBySamplerIdShift(samplerDef))
                {
                    sampler = samplerDef.GetSource(0);
                    handleType = TextureHandleType.SeparateSamplerId;
                }
            }
            else if (sampler.Type == OperandType.Constant && (sampler.Value & TextureIdMask) == 0)
            {
                // t | constant sampler bits
                handleType = TextureHandleType.SeparateConstantSamplerHandle;
            }

            if (texture.Type != OperandType.ConstantBuffer)
            {
                return false;
            }

            if (handleType == TextureHandleType.SeparateConstantSamplerHandle)
            {
                Bind(
                    resourceManager,
                    gpuAccessor,
                    texOp,
                    TextureHandle.PackOffsets(texture.GetCbufOffset(), (sampler.Value >> SamplerIdShift) & 0xfff, handleType),
                    TextureHandle.PackSlots(texture.GetCbufSlot(), 0),
                    queryType,
                    isImage: false);

                return true;
            }

            if (sampler.Type == OperandType.ConstantBuffer)
            {
                Bind(
                    resourceManager,
                    gpuAccessor,
                    texOp,
                    TextureHandle.PackOffsets(texture.GetCbufOffset(), sampler.GetCbufOffset(), handleType),
                    TextureHandle.PackSlots(texture.GetCbufSlot(), sampler.GetCbufSlot()),
                    queryType,
                    isImage: false);

                return true;
            }

            return false;
        }

        private static bool IsShiftBySamplerIdShift(Operation shift)
        {
            Operand amount = shift.GetSource(1);

            return amount.Type == OperandType.Constant && amount.Value == SamplerIdShift;
        }

        private static bool TryBindImage(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor, TextureOperation texOp)
        {
            Operand handle = IrUtil.FindLastOperation(texOp.GetSource(0), block);

            if (handle.Type != OperandType.ConstantBuffer)
            {
                return false;
            }

            int cbOffset = handle.GetCbufOffset();
            int cbSlot = handle.GetCbufSlot();

            if (texOp.Format == TextureFormat.Unknown)
            {
                texOp.Format = texOp.Inst == IrOp.ImageAtomic
                    ? ShaderProperties.GetTextureFormatAtomic(gpuAccessor, cbOffset, cbSlot)
                    : ShaderProperties.GetTextureFormat(gpuAccessor, cbOffset, cbSlot);
            }

            bool queryType = texOp.Type == SamplerType.TextureBuffer;

            Bind(resourceManager, gpuAccessor, texOp, cbOffset, cbSlot, queryType, isImage: true);
            return true;
        }

        /// <summary>
        /// The operation that defines the value: its own, or through a phi whose sources all are ORs of the same two
        /// constant-buffer words (then the first source's).
        /// </summary>
        private static bool TryGetDefinition(INode definition, out Operation operation)
        {
            if (definition is PhiNode phi)
            {
                Operand first = phi.GetSource(0);

                for (int index = 1; index < phi.SourcesCount; index++)
                {
                    if (!IsSameWordOr(first, phi.GetSource(index)))
                    {
                        operation = null;
                        return false;
                    }
                }

                definition = first.AsgOp;
            }

            operation = definition as Operation;
            return operation != null;
        }

        // Both locals defined by an OR of the same two constant-buffer words, in the same order.
        private static bool IsSameWordOr(Operand x, Operand y)
        {
            if (x.Type != OperandType.LocalVariable || y.Type != OperandType.LocalVariable)
            {
                return false;
            }

            return x.AsgOp is Operation xOp &&
                   y.AsgOp is Operation yOp &&
                   xOp.Inst == IrOp.BitwiseOr &&
                   yOp.Inst == IrOp.BitwiseOr &&
                   IsSameWord(xOp.GetSource(0), yOp.GetSource(0)) &&
                   IsSameWord(xOp.GetSource(1), yOp.GetSource(1));
        }

        private static bool IsSameWord(Operand x, Operand y)
        {
            return x.Type == OperandType.ConstantBuffer && y.Type == OperandType.ConstantBuffer && x.Value == y.Value;
        }

        /// <summary>
        /// The constant-buffer word of "word &amp; mask" (either order), or null. Of two words, the mask can't be checked: the
        /// one not in c[1] (where the official drivers keep compiler constants) is taken; if both are in c[1], the second.
        /// </summary>
        private static Operand GetMaskedWord(Operation and, uint mask)
        {
            Operand a = and.GetSource(0);
            Operand b = and.GetSource(1);

            if (a.Type == OperandType.ConstantBuffer && b.Type == OperandType.ConstantBuffer)
            {
                return a.GetCbufSlot() == 1 ? b : a;
            }

            if (a.Type == OperandType.ConstantBuffer && b.Type == OperandType.Constant)
            {
                return (uint)b.Value == mask ? a : null;
            }

            if (a.Type == OperandType.Constant && b.Type == OperandType.ConstantBuffer)
            {
                return (uint)a.Value == mask ? b : null;
            }

            return null;
        }

        /// <summary>
        /// Binds the access to the texture or image at the handle location. With <paramref name="queryType"/>, the type comes
        /// from the GPU state: a query takes it as it is; a buffer access that is really 1D becomes 2D (Sample1DAs2D, with a
        /// 0 y coordinate) and, for a fetch without LOD, gets LOD 0.
        /// </summary>
        private static void Bind(
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TextureOperation texOp,
            int cbOffset,
            int cbSlot,
            bool queryType,
            bool isImage)
        {
            if (queryType)
            {
                SamplerType type = gpuAccessor.QuerySamplerType(cbOffset, cbSlot);

                if (texOp.Inst.IsTextureQuery())
                {
                    texOp.Type = type;
                }
                else if (texOp.Type == SamplerType.TextureBuffer && type == SamplerType.Texture1D)
                {
                    int coordsCount = 2;

                    if (AmpereEmit.Sample1DAs2D)
                    {
                        type = SamplerType.Texture2D;
                        texOp.InsertSource(coordsCount++, Const(0));
                    }

                    if (!isImage &&
                        (texOp.Flags & TextureFlags.IntCoords) != 0 &&
                        (texOp.Flags & TextureFlags.LodLevel) == 0)
                    {
                        texOp.SetLodLevelFlag();
                        texOp.InsertSource(coordsCount, Const(0));
                    }

                    texOp.Type = type;
                }
            }

            SetBindingPair binding = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                texOp.Type,
                texOp.Format,
                texOp.Flags & ~TextureFlags.Bindless,
                cbSlot,
                cbOffset);

            texOp.SetBinding(binding);
        }
    }
}
