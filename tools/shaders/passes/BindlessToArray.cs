// Bindless to array: a bindless texture access whose handle is a constant-buffer word at a computed index becomes an indexed
// access into an array of bound textures that starts at the word the index is added to. Two forms:
// - RunPassOgl (OpenGL target only): handle = cb2[(x + base) >> 2 >> 2], array of a fixed 4 textures indexed by x >> 3.
// - RunPass: handle = cb[vec][elem] with both indices locals, array length from the GPU accessor. No caller in our
//   translator: on Vulkan an NVN2 uniform block's size is not known offline (our former ampere-no-bindless-to-array change).
// Also holds MinimumArrayLength, which BindlessElimination uses for its pool arrays.
//
// Derived from Ryujinx's Translation/Optimizations/BindlessToArray (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Passes
{
    static class BindlessToArray
    {
        // NVN's texture handles constant buffer.
        private const int NvnTextureCbSlot = 2;
        private const int OglArrayLength = 4;

        // Arrays of 1 or 0 elements are not treated as arrays.
        public const int MinimumArrayLength = 2;

        public static void RunPassOgl(BasicBlock block, ResourceManager resourceManager)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is not TextureOperation texOp || (texOp.Flags & TextureFlags.Bindless) == 0)
                {
                    continue;
                }

                if (texOp.GetSource(0).AsgOp is not Operation handleLoad || !IsHandleLoad(handleLoad))
                {
                    continue;
                }

                Operand slot = handleLoad.GetSource(0);

                if (slot.Type != OperandType.Constant ||
                    !resourceManager.TryGetConstantBufferSlot(slot.Value, out int cbSlot) ||
                    cbSlot != NvnTextureCbSlot)
                {
                    continue;
                }

                if (!IsFieldZero(handleLoad))
                {
                    continue;
                }

                // Word index ((x + base) >> 2) >> 2. Ryujinx's FIXME: the shift amounts aren't checked, and the array length
                // is a guess; a failed match leaves the texture unbound, which is no better.
                if (handleLoad.GetSource(2).AsgOp is not Operation shift1 || shift1.Inst != IrOp.ShiftRightU32 ||
                    shift1.GetSource(0).AsgOp is not Operation shift2 || shift2.Inst != IrOp.ShiftRightU32 ||
                    shift2.GetSource(0).AsgOp is not Operation add || add.Inst != IrOp.Add)
                {
                    continue;
                }

                Operand baseOffset = add.GetSource(1);

                if (baseOffset.Type != OperandType.Constant)
                {
                    continue;
                }

                TurnIntoArray(resourceManager, texOp, NvnTextureCbSlot, baseOffset.Value / 4, OglArrayLength);

                Operand index = Local();
                Operand x = add.GetSource(0);

                Operation toIndex = new(IrOp.ShiftRightU32, index, x, Const(3));

                block.Operations.AddBefore(node, toIndex);

                texOp.SetSource(0, index);
            }
        }

        public static void RunPass(BasicBlock block, ResourceManager resourceManager, IGpuAccessor gpuAccessor)
        {
            for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
            {
                if (node.Value is not TextureOperation texOp || (texOp.Flags & TextureFlags.Bindless) == 0)
                {
                    continue;
                }

                Operand handle = IrUtil.FindLastOperation(texOp.GetSource(0), block);

                if (handle.AsgOp is not Operation handleLoad)
                {
                    continue;
                }

                // A texture handle ORed with a separate sampler handle from another constant-buffer word.
                int samplerCbSlot = 0;
                int samplerCbOffset = 0;
                bool hasSamplerHandle = false;

                if (handleLoad.Inst == IrOp.BitwiseOr)
                {
                    Operand a = IrUtil.FindLastOperation(handleLoad.GetSource(0), block);
                    Operand b = IrUtil.FindLastOperation(handleLoad.GetSource(1), block);

                    if (a.Type == OperandType.ConstantBuffer && b.AsgOp is Operation)
                    {
                        handleLoad = b.AsgOp as Operation;
                        samplerCbSlot = a.GetCbufSlot();
                        samplerCbOffset = a.GetCbufOffset();
                        hasSamplerHandle = true;
                    }
                    else if (a.AsgOp is Operation && b.Type == OperandType.ConstantBuffer)
                    {
                        handleLoad = a.AsgOp as Operation;
                        samplerCbSlot = b.GetCbufSlot();
                        samplerCbOffset = b.GetCbufOffset();
                        hasSamplerHandle = true;
                    }
                }

                if (!IsHandleLoad(handleLoad))
                {
                    continue;
                }

                Operand slot = handleLoad.GetSource(0);

                if (slot.Type != OperandType.Constant || !resourceManager.TryGetConstantBufferSlot(slot.Value, out int cbSlot))
                {
                    continue;
                }

                if (!IsFieldZero(handleLoad))
                {
                    continue;
                }

                Operand vecIndex = handleLoad.GetSource(2);
                Operand elemIndex = handleLoad.GetSource(3);

                if (vecIndex.Type != OperandType.LocalVariable || elemIndex.Type != OperandType.LocalVariable)
                {
                    continue;
                }

                int arraySlot = hasSamplerHandle ? TextureHandle.PackSlots(cbSlot, samplerCbSlot) : cbSlot;
                int handleIndex = hasSamplerHandle
                    ? TextureHandle.PackOffsets(0, samplerCbOffset, TextureHandleType.SeparateSamplerHandle)
                    : 0;

                int length = Math.Max(MinimumArrayLength, gpuAccessor.QueryTextureArrayLengthFromBuffer(cbSlot));

                TurnIntoArray(resourceManager, texOp, arraySlot, handleIndex, length);

                // index = min(vec * 2 + elem / 2, length - 1): handles are 64-bit, two per 128-bit vector.
                Operand vecTimesTwo = Local();
                Operand elemHalf = Local();
                Operand index = Local();
                Operand clamped = Local();

                block.Operations.AddBefore(node, new Operation(IrOp.ShiftLeft, vecTimesTwo, vecIndex, Const(1)));
                block.Operations.AddBefore(node, new Operation(IrOp.ShiftRightU32, elemHalf, elemIndex, Const(1)));
                block.Operations.AddBefore(node, new Operation(IrOp.Add, index, vecTimesTwo, elemHalf));
                block.Operations.AddBefore(node, new Operation(IrOp.MinimumU32, clamped, index, Const(length - 1)));

                texOp.SetSource(0, clamped);
            }
        }

        // A constant-buffer load (slot, field, vector, element).
        private static bool IsHandleLoad(Operation operation)
        {
            return operation.Inst == IrOp.Load && operation.StorageKind == StorageKind.ConstantBuffer && operation.SourcesCount == 4;
        }

        private static bool IsFieldZero(Operation handleLoad)
        {
            Operand field = handleLoad.GetSource(1);

            return field.Type == OperandType.Constant && field.Value == 0;
        }

        private static void TurnIntoArray(ResourceManager resourceManager, TextureOperation texOp, int cbSlot, int handleIndex, int length)
        {
            SetBindingPair binding = resourceManager.GetTextureOrImageBinding(
                texOp.Inst,
                texOp.Type,
                texOp.Format,
                texOp.Flags & ~TextureFlags.Bindless,
                cbSlot,
                handleIndex,
                length);

            texOp.TurnIntoArray(binding);
        }
    }
}
