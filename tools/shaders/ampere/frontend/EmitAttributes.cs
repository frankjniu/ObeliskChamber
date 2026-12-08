// SPDX-License-Identifier: MIT
// The Ampere front end's emitters for attribute I/O and special registers, called by AmpereEmit.cs with the decoded Ampere
// fields: ALD and AST (input, output and per-patch attributes, with the fixed-function to user attribute remap and the
// Vulkan instance and vertex index), IPA.PASS (perspective inputs times 1/w, fragment coordinates with render scale and y
// flip, halved primitive id, the front-facing workaround for hosts with that bug), OUT (vertex emit and primitive cut) and
// S2R (lane id and lane masks emulated on subgroups wider than 32, invocation info by stage).
//
// Derived from Ryujinx's Instructions/InstEmitAttribute and InstEmitMove (MIT, Copyright (c) Ryujinx Team and Contributors)
// with the same results: the same operations and locals and constants created in the same order, and the same log text.
// Register operands are Register(r, Gpr) as in Ryujinx's GetSrcReg/GetDest, so RZ (255) is a register here, not Const(0).

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Instructions
{
    static partial class AmpereEmit
    {
        static Operand GprRegister(int reg) => Register(reg, RegisterType.Gpr);

        // ---- ALD ----------------------------------------------------------------------------------------------------

        /// ALD Rd, a[Ra + imm11], Rb (vertex); alSize 0..3 = 32, 64, 96, 128 bits; o reads outputs, p per-patch attributes.
        static void EmitAld(EmitterContext context, int dest, int srcA, int srcB, int imm11, bool p, bool o, int alSize)
        {
            bool phys = !p && imm11 == 0 && srcA != RegisterConsts.RegisterZeroIndex;

            // Some of those attributes are per invocation,
            // so we should ignore any primitive vertex indexing for those.
            bool hasPrimitiveVertex = Translation.AttributeMap.HasPrimitiveVertex(context.TranslatorContext.Definitions.Stage, o) && !p;

            if (!phys)
            {
                hasPrimitiveVertex &= HasPrimitiveVertex(imm11);
            }

            Operand primVertex = hasPrimitiveVertex ? context.Copy(GprRegister(srcB)) : null;

            for (int index = 0; index < alSize + 1; index++)
            {
                Register rd = new(dest + index, RegisterType.Gpr);

                if (rd.IsRZ)
                {
                    break;
                }

                if (phys)
                {
                    Operand offset = context.ISubtract(GprRegister(srcA), Const(AttributeConsts.UserAttributeBase));
                    Operand vecIndex = context.ShiftRightU32(offset, Const(4));
                    Operand elemIndex = context.BitwiseAnd(context.ShiftRightU32(offset, Const(2)), Const(3));

                    StorageKind storageKind = o ? StorageKind.Output : StorageKind.Input;

                    context.Copy(Register(rd), context.Load(storageKind, IoVariable.UserDefined, primVertex, vecIndex, elemIndex));
                }
                else if (srcB == RegisterConsts.RegisterZeroIndex || p)
                {
                    int offset = FixedFuncToUserAttribute(context.TranslatorContext, imm11 + index * 4, o);
                    bool isOutput = o && CanLoadOutput(offset);

                    if (!p && !isOutput && TryConvertIdToIndexForVulkan(context, offset, out Operand value))
                    {
                        context.Copy(Register(rd), value);
                    }
                    else
                    {
                        value = Translation.AttributeMap.GenerateAttributeLoad(context, primVertex, offset, isOutput, p);

                        if ((!context.TranslatorContext.Definitions.SupportsScaledVertexFormats || context.VertexAsCompute) &&
                            context.TranslatorContext.Stage == ShaderStage.Vertex &&
                            !o &&
                            offset >= 0x80 &&
                            offset < 0x280)
                        {
                            // The host does not support scaled vertex formats, the attribute is fetched with an integer
                            // format and converted to float here.
                            AttributeType type = context.TranslatorContext.Definitions.GetAttributeType((offset - 0x80) >> 4);

                            if (type == AttributeType.Sscaled)
                            {
                                value = context.IConvertS32ToFP32(value);
                            }
                            else if (type == AttributeType.Uscaled)
                            {
                                value = context.IConvertU32ToFP32(value);
                            }
                        }
                        else if (offset == AttributeConsts.PrimitiveId && context.TranslatorContext.Definitions.HalvePrimitiveId)
                        {
                            value = context.ShiftRightS32(value, Const(1));
                        }

                        context.Copy(Register(rd), value);
                    }
                }
                else
                {
                    int offset = FixedFuncToUserAttribute(context.TranslatorContext, imm11 + index * 4, o);
                    bool isOutput = o && CanLoadOutput(offset);

                    context.Copy(Register(rd), Translation.AttributeMap.GenerateAttributeLoad(context, primVertex, offset, isOutput, false));
                }
            }
        }

        // ---- AST ----------------------------------------------------------------------------------------------------

        /// AST a[Ra + imm11], Rsrc; the vertex operand is not read (outputs are per invocation).
        static void EmitAst(EmitterContext context, int src, int srcA, int imm11, bool p, int alSize)
        {
            bool phys = !p && imm11 == 0 && srcA != RegisterConsts.RegisterZeroIndex;

            for (int index = 0; index < alSize + 1; index++)
            {
                if (src + index > RegisterConsts.RegisterZeroIndex)
                {
                    break;
                }

                Register rd = new(src + index, RegisterType.Gpr);

                if (phys)
                {
                    Operand offset = context.ISubtract(GprRegister(srcA), Const(AttributeConsts.UserAttributeBase));
                    Operand vecIndex = context.ShiftRightU32(offset, Const(4));
                    Operand elemIndex = context.BitwiseAnd(context.ShiftRightU32(offset, Const(2)), Const(3));
                    Operand invocationId = Translation.AttributeMap.HasInvocationId(context.TranslatorContext.Definitions.Stage, isOutput: true)
                        ? context.Load(StorageKind.Input, IoVariable.InvocationId)
                        : null;

                    context.Store(StorageKind.Output, IoVariable.UserDefined, invocationId, vecIndex, elemIndex, Register(rd));
                }
                else
                {
                    // Indirect stores through Ra with a nonzero offset are not supported (as in Ryujinx).
                    int offset = imm11 + index * 4;

                    if (!context.TranslatorContext.AttributeUsage.IsUsedOutputAttribute(offset))
                    {
                        return;
                    }

                    offset = FixedFuncToUserAttribute(context.TranslatorContext, offset, isOutput: true);
                    Translation.AttributeMap.GenerateAttributeStore(context, offset, p, Register(rd));
                }
            }
        }

        // ---- IPA ----------------------------------------------------------------------------------------------------

        /// IPA.PASS Rd, a[imm10]: not indexed, no multiply operand, no saturation (AmpereEmit rejects the other forms). The
        /// sample mode (centroid) is not read: the input is read as at the pixel centre.
        static void EmitIpaPass(EmitterContext context, int dest, int imm10)
        {
            TryFixedFuncToUserAttributeIpa(context, imm10, out Operand res);

            if (imm10 is >= AttributeConsts.UserAttributeBase and < AttributeConsts.UserAttributeEnd)
            {
                int index = (imm10 - AttributeConsts.UserAttributeBase) >> 4;

                if (context.TranslatorContext.Definitions.ImapTypes[index].GetFirstUsedType() == PixelImap.Perspective)
                {
                    res = context.FPMultiply(res, context.Load(StorageKind.Input, IoVariable.FragmentCoord, null, Const(3)));
                }
            }
            else if (imm10 is AttributeConsts.PositionX or AttributeConsts.PositionY)
            {
                // FragCoord X/Y must be divided by the render target scale, if resolution scaling is active,
                // because the shader code is not expecting scaled values.
                res = context.FPDivide(res, context.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.RenderScale), Const(0)));

                if (imm10 == AttributeConsts.PositionY && context.TranslatorContext.Options.TargetApi != TargetApi.OpenGL)
                {
                    // If YNegate is enabled, the fragment coordinates are flipped vertically, unless the API supports
                    // changing the origin (only OpenGL does).
                    if (context.TranslatorContext.Definitions.YNegateEnabled)
                    {
                        Operand viewportHeight = context.Load(StorageKind.ConstantBuffer, 0, Const((int)SupportBufferField.ViewportSize), Const(1));

                        res = context.FPSubtract(viewportHeight, res);
                    }
                }
            }
            else if (imm10 == AttributeConsts.PrimitiveId && context.TranslatorContext.Definitions.HalvePrimitiveId)
            {
                // Quads drawn as two triangles each: halve the primitive id.
                res = context.ShiftRightS32(res, Const(1));
            }
            else if (imm10 == AttributeConsts.FrontFacing && context.TranslatorContext.GpuAccessor.QueryHostHasFrontFacingBug())
            {
                // gl_FrontFacing sometimes has incorrect (flipped) values depending how it is accessed on Intel GPUs.
                // This weird trick makes it behave.
                res = context.ICompareLess(context.INegate(context.FP32ConvertToS32(context.ConditionalSelect(res, ConstF(1f), ConstF(0f)))), Const(0));
            }

            context.Copy(GprRegister(dest), res);
        }

        // ---- OUT ----------------------------------------------------------------------------------------------------

        /// OUT with type bits 1 = emit, 2 = cut (both = emit then cut).
        static void EmitOut(EmitterContext context, int outType)
        {
            bool emit = (outType & 1) != 0;
            bool cut = (outType & 2) != 0;

            if (!(emit || cut))
            {
                context.TranslatorContext.GpuAccessor.Log("Invalid OUT encoding.");
            }

            if (emit)
            {
                if (context.TranslatorContext.Definitions.LastInVertexPipeline)
                {
                    context.PrepareForVertexReturn(out Operand tempXLocal, out Operand tempYLocal, out Operand tempZLocal);

                    context.EmitVertex();

                    // Restore output position value before transformation.

                    if (tempXLocal != null)
                    {
                        context.Copy(context.Load(StorageKind.Input, IoVariable.Position, null, Const(0)), tempXLocal);
                    }

                    if (tempYLocal != null)
                    {
                        context.Copy(context.Load(StorageKind.Input, IoVariable.Position, null, Const(1)), tempYLocal);
                    }

                    if (tempZLocal != null)
                    {
                        context.Copy(context.Load(StorageKind.Input, IoVariable.Position, null, Const(2)), tempZLocal);
                    }
                }
                else
                {
                    context.EmitVertex();
                }
            }

            if (cut)
            {
                context.EndPrimitive();
            }
        }

        // ---- S2R ----------------------------------------------------------------------------------------------------

        /// S2R Rd, SR: special registers this translator does not model read as 0.
        static void EmitS2r(EmitterContext context, int dest, SReg sReg)
        {
            Operand src;

            switch (sReg)
            {
                case SReg.LaneId:
                    src = EmitLoadSubgroupLaneId(context);
                    break;

                case SReg.InvocationId:
                    src = context.Load(StorageKind.Input, IoVariable.InvocationId);
                    break;

                case SReg.YDirection:
                    src = ConstF(1); // Not read from the Y direction GPU register.
                    break;

                case SReg.ThreadKill:
                    src = context.TranslatorContext.Definitions.Stage == ShaderStage.Fragment ? context.Load(StorageKind.Input, IoVariable.ThreadKill) : Const(0);
                    break;

                case SReg.InvocationInfo:
                    if (context.TranslatorContext.Definitions.Stage is not ShaderStage.Compute and not ShaderStage.Fragment)
                    {
                        // The lowest 8 bits hold a primitive index used only for ISBE offsets: kept 0.
                        if (context.TranslatorContext.Definitions.Stage is ShaderStage.TessellationControl or
                            ShaderStage.TessellationEvaluation)
                        {
                            src = context.ShiftLeft(context.Load(StorageKind.Input, IoVariable.PatchVertices), Const(16));
                        }
                        else
                        {
                            src = Const(context.TranslatorContext.Definitions.InputTopology.InputVertexCount << 16);
                        }
                    }
                    else
                    {
                        src = Const(0);
                    }

                    break;

                case SReg.TId:
                    Operand tidX = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(0));
                    Operand tidY = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(1));
                    Operand tidZ = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(2));

                    tidY = context.ShiftLeft(tidY, Const(16));
                    tidZ = context.ShiftLeft(tidZ, Const(26));

                    src = context.BitwiseOr(tidX, context.BitwiseOr(tidY, tidZ));
                    break;

                case SReg.TIdX:
                    src = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(0));
                    break;
                case SReg.TIdY:
                    src = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(1));
                    break;
                case SReg.TIdZ:
                    src = context.Load(StorageKind.Input, IoVariable.ThreadId, null, Const(2));
                    break;

                case SReg.CtaIdX:
                    src = context.Load(StorageKind.Input, IoVariable.CtaId, null, Const(0));
                    break;
                case SReg.CtaIdY:
                    src = context.Load(StorageKind.Input, IoVariable.CtaId, null, Const(1));
                    break;
                case SReg.CtaIdZ:
                    src = context.Load(StorageKind.Input, IoVariable.CtaId, null, Const(2));
                    break;

                case SReg.EqMask:
                    src = EmitLoadSubgroupMask(context, IoVariable.SubgroupEqMask);
                    break;
                case SReg.LtMask:
                    src = EmitLoadSubgroupMask(context, IoVariable.SubgroupLtMask);
                    break;
                case SReg.LeMask:
                    src = EmitLoadSubgroupMask(context, IoVariable.SubgroupLeMask);
                    break;
                case SReg.GtMask:
                    src = EmitLoadSubgroupMask(context, IoVariable.SubgroupGtMask);
                    break;
                case SReg.GeMask:
                    src = EmitLoadSubgroupMask(context, IoVariable.SubgroupGeMask);
                    break;

                default:
                    src = Const(0);
                    break;
            }

            context.Copy(GprRegister(dest), src);
        }

        // The Maxwell lane id (0..31) on any host subgroup size: the host lane masked to 32 when the subgroup is wider.
        static Operand EmitLoadSubgroupLaneId(EmitterContext context)
        {
            if (context.TranslatorContext.GpuAccessor.QueryHostSubgroupSize() <= 32)
            {
                return context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
            }

            Operand lane = context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
            return context.ConditionalSelect(IsNativeWarp(context), lane, context.BitwiseAnd(lane, Const(0x1f)));
        }

        // A 32-bit lane mask on any host subgroup size: the mask word of the lane's 32-lane group.
        static Operand EmitLoadSubgroupMask(EmitterContext context, IoVariable ioVariable)
        {
            int subgroupSize = context.TranslatorContext.GpuAccessor.QueryHostSubgroupSize();

            if (subgroupSize <= 32)
            {
                return context.Load(StorageKind.Input, ioVariable, null, Const(0));
            }
            else if (subgroupSize == 64)
            {
                Operand laneId = context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
                Operand low = context.Load(StorageKind.Input, ioVariable, null, Const(0));
                Operand high = context.Load(StorageKind.Input, ioVariable, null, Const(1));

                return context.ConditionalSelect(context.BitwiseAnd(laneId, Const(32)), high, low);
            }
            else
            {
                Operand laneId = context.Load(StorageKind.Input, IoVariable.SubgroupLaneId);
                Operand element = context.ConditionalSelect(IsNativeWarp(context), Const(0), context.ShiftRightU32(laneId, Const(5)));

                Operand res = context.Load(StorageKind.Input, ioVariable, null, Const(0));
                res = context.ConditionalSelect(
                    context.ICompareEqual(element, Const(1)),
                    context.Load(StorageKind.Input, ioVariable, null, Const(1)), res);
                res = context.ConditionalSelect(
                    context.ICompareEqual(element, Const(2)),
                    context.Load(StorageKind.Input, ioVariable, null, Const(2)), res);
                res = context.ConditionalSelect(
                    context.ICompareEqual(element, Const(3)),
                    context.Load(StorageKind.Input, ioVariable, null, Const(3)), res);

                return res;
            }
        }

        // ---- attribute helpers --------------------------------------------------------------------------------------

        static bool HasPrimitiveVertex(int attr)
        {
            return attr is not AttributeConsts.PrimitiveId and
                   not AttributeConsts.TessCoordX and
                   not AttributeConsts.TessCoordY;
        }

        static bool CanLoadOutput(int attr)
        {
            return attr is not AttributeConsts.TessCoordX and not AttributeConsts.TessCoordY;
        }

        static bool TryFixedFuncToUserAttributeIpa(EmitterContext context, int attr, out Operand selectedAttr)
        {
            if (attr is >= AttributeConsts.FrontColorDiffuseR and < AttributeConsts.BackColorDiffuseR)
            {
                // Front colour, also for back faces (two-sided colour is not emulated).
                selectedAttr = GenerateIpaLoad(context, FixedFuncToUserAttribute(context.TranslatorContext, attr, isOutput: false));
                return true;
            }
            else if (attr == AttributeConsts.FogCoord)
            {
                // The fixed-function fog is not emulated.
                selectedAttr = GenerateIpaLoad(context, FixedFuncToUserAttribute(context.TranslatorContext, attr, isOutput: false));
                return true;
            }
            else if (attr is >= AttributeConsts.BackColorDiffuseR and < AttributeConsts.ClipDistance0)
            {
                selectedAttr = ConstF(((attr >> 2) & 3) == 3 ? 1f : 0f);
                return true;
            }
            else if (attr is >= AttributeConsts.TexCoordBase and < AttributeConsts.TexCoordEnd)
            {
                selectedAttr = GenerateIpaLoad(context, FixedFuncToUserAttribute(context.TranslatorContext, attr, isOutput: false));
                return true;
            }

            selectedAttr = GenerateIpaLoad(context, attr);
            return false;
        }

        static Operand GenerateIpaLoad(EmitterContext context, int offset)
        {
            return Translation.AttributeMap.GenerateAttributeLoad(context, null, offset, isOutput: false, isPerPatch: false);
        }

        static int FixedFuncToUserAttribute(TranslatorContext translatorContext, int attr, bool isOutput)
        {
            bool supportsLayerFromVertexOrTess = translatorContext.GpuAccessor.QueryHostSupportsLayerVertexTessellation();
            int fixedStartAttr = supportsLayerFromVertexOrTess ? 0 : 1;

            if (attr == AttributeConsts.Layer && translatorContext.Definitions.Stage != ShaderStage.Geometry && !supportsLayerFromVertexOrTess)
            {
                attr = FixedFuncToUserAttribute(translatorContext, attr, AttributeConsts.Layer, 0, isOutput);
                translatorContext.SetLayerOutputAttribute(attr);
            }
            else if (attr == AttributeConsts.FogCoord)
            {
                attr = FixedFuncToUserAttribute(translatorContext, attr, AttributeConsts.FogCoord, fixedStartAttr, isOutput);
            }
            else if (attr is >= AttributeConsts.FrontColorDiffuseR and < AttributeConsts.ClipDistance0)
            {
                attr = FixedFuncToUserAttribute(translatorContext, attr, AttributeConsts.FrontColorDiffuseR, fixedStartAttr + 1, isOutput);
            }
            else if (attr is >= AttributeConsts.TexCoordBase and < AttributeConsts.TexCoordEnd)
            {
                attr = FixedFuncToUserAttribute(translatorContext, attr, AttributeConsts.TexCoordBase, fixedStartAttr + 5, isOutput);
            }

            return attr;
        }

        static int FixedFuncToUserAttribute(TranslatorContext translatorContext, int attr, int baseAttr, int baseIndex, bool isOutput)
        {
            int index = (attr - baseAttr) >> 4;
            int userAttrIndex = translatorContext.AttributeUsage.GetFreeUserAttribute(isOutput, baseIndex + index);

            if ((uint)userAttrIndex < Constants.MaxAttributes)
            {
                attr = AttributeConsts.UserAttributeBase + userAttrIndex * 16 + (attr & 0xf);
            }
            else
            {
                translatorContext.GpuAccessor.Log($"No enough user attributes for fixed attribute offset 0x{attr:X}.");
            }

            return attr;
        }

        static bool TryConvertIdToIndexForVulkan(EmitterContext context, int attr, out Operand value)
        {
            if (context.TranslatorContext.Options.TargetApi == TargetApi.Vulkan)
            {
                if (attr == AttributeConsts.InstanceId)
                {
                    value = context.ISubtract(
                        context.Load(StorageKind.Input, IoVariable.InstanceIndex),
                        context.Load(StorageKind.Input, IoVariable.BaseInstance));
                    return true;
                }
                else if (attr == AttributeConsts.VertexId)
                {
                    value = context.Load(StorageKind.Input, IoVariable.VertexIndex);
                    return true;
                }
            }

            value = null;
            return false;
        }
    }
}
