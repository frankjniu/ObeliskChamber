// The code the translator adds around a stage's own code, emitted into the emitter context. At the start of main: the
// point size write of vertex shaders, and for vertex and geometry shaders run as compute the bounds checks and the
// vertex index or topology remap reads. Before each return of main: for the last vertex-pipeline stage, emulated
// transform feedback writes, the viewport transform (when the host must undo it) and the depth range conversion; for
// geometry shaders using passthrough on a host without it, the passthrough vertices; for fragment shaders the alpha to
// coverage dither, depth and alpha test, and the colour outputs from their registers (with a red/blue swap for BGRA
// targets when the host has no BGRA formats); and for vertex and geometry as compute, the vertex written out or the
// index buffer padded.
//
// Derived from Ryujinx's Translation/EmitterContext (EmitStart, PrepareForVertexReturn, PrepareForReturn,
// GenerateAlphaToCoverageDitherDiscard; MIT, Copyright (c) Ryujinx Team and Contributors) with the same results: the
// same operations in the same order, and the same gpu accessor queries in the same order.

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System;
using System.Diagnostics;
using System.Numerics;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Translation
{
    partial class EmitterContext
    {
        private ShaderDefinitions Definitions => TranslatorContext.Definitions;
        private IGpuAccessor GpuAccessor => TranslatorContext.GpuAccessor;

        // ---- prologue ----------------------------------------------------------------------------------------------------

        private void EmitStart()
        {
            // Vertex A is followed by vertex B, which has the prologue.
            if (TranslatorContext.Options.Flags.HasFlag(TranslationFlags.VertexA))
            {
                return;
            }

            // Vulkan requires the point size to be always written on the shader if the primitive topology is points.
            // OpenGL requires the point size to be always written on the shader if PROGRAM_POINT_SIZE is set.
            if (Definitions.Stage == ShaderStage.Vertex)
            {
                this.Store(StorageKind.Output, IoVariable.PointSize, null, ConstF(Definitions.PointSize));
            }

            if (VertexAsCompute)
            {
                EmitVertexAsComputeStart();
            }
        }

        /// <summary>
        /// Vertex/geometry as compute: invocation (x, y) is (vertex or primitive, instance). Out-of-range invocations
        /// return; a vertex shader reads its vertex index from the index buffer, a geometry shader the input vertices of
        /// its primitive from the topology remap buffer.
        /// </summary>
        private void EmitVertexAsComputeStart()
        {
            int vertexInfoCbBinding = ResourceManager.Reservations.VertexInfoConstantBufferBinding;
            int countFieldIndex = TranslatorContext.Stage == ShaderStage.Vertex
                ? (int)VertexInfoBufferField.VertexCounts
                : (int)VertexInfoBufferField.GeometryCounts;

            Operand outputVertexOffset = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(0));
            Operand vertexCount = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const(countFieldIndex), Const(0));

            ReturnIf(this.ICompareGreaterOrEqualUnsigned(outputVertexOffset, vertexCount));

            Operand outputInstanceOffset = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(1));
            Operand instanceCount = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(1));
            Operand firstVertex = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(2));
            Operand firstInstance = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(3));
            Operand ibBaseOffset = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.GeometryCounts), Const(3));

            ReturnIf(this.ICompareGreaterOrEqualUnsigned(outputInstanceOffset, instanceCount));

            if (TranslatorContext.Stage == ShaderStage.Vertex)
            {
                Operand vertexIndexVr = Local();

                this.TextureSample(
                    SamplerType.TextureBuffer,
                    TextureFlags.IntCoords,
                    ResourceManager.Reservations.GetIndexBufferTextureSetAndBinding(),
                    1,
                    [vertexIndexVr],
                    [this.IAdd(ibBaseOffset, outputVertexOffset)]);

                this.Store(StorageKind.LocalMemory, ResourceManager.LocalVertexIndexVertexRateMemoryId, this.IAdd(firstVertex, vertexIndexVr));
                this.Store(StorageKind.LocalMemory, ResourceManager.LocalVertexIndexInstanceRateMemoryId, this.IAdd(firstInstance, outputInstanceOffset));
            }
            else if (TranslatorContext.Stage == ShaderStage.Geometry)
            {
                int inputVertices = Definitions.InputTopology.InputVertexCount;

                Operand baseVertex = this.IMultiply(outputVertexOffset, Const(inputVertices));

                for (int index = 0; index < inputVertices; index++)
                {
                    Operand vertexIndex = Local();

                    this.TextureSample(
                        SamplerType.TextureBuffer,
                        TextureFlags.IntCoords,
                        ResourceManager.Reservations.GetTopologyRemapBufferTextureSetAndBinding(),
                        1,
                        [vertexIndex],
                        [this.IAdd(baseVertex, Const(index))]);

                    this.Store(StorageKind.LocalMemory, ResourceManager.LocalTopologyRemapMemoryId, Const(index), vertexIndex);
                }

                this.Store(StorageKind.LocalMemory, ResourceManager.LocalGeometryOutputVertexCountMemoryId, Const(0));
                this.Store(StorageKind.LocalMemory, ResourceManager.LocalGeometryOutputIndexCountMemoryId, Const(0));
            }
        }

        private void ReturnIf(Operand condition)
        {
            Operand lblContinue = Label();

            this.BranchIfFalse(lblContinue, condition);
            this.Return();
            this.MarkLabel(lblContinue);
        }

        // ---- epilogue: vertex pipeline -----------------------------------------------------------------------------------

        public void PrepareForVertexReturn()
        {
            // Emulated transform feedback, vertex shaders only: other stages may make more primitives, which would need
            // the output compacted after it is written.
            if (!GpuAccessor.QueryHostSupportsTransformFeedback() &&
                GpuAccessor.QueryTransformFeedbackEnabled() &&
                TranslatorContext.Stage == ShaderStage.Vertex)
            {
                WriteEmulatedTransformFeedback();
            }

            // The host's viewport transform cannot be turned off: map the position back so that it undoes it.
            if (Definitions.ViewportTransformDisable)
            {
                Operand x = this.Load(StorageKind.Output, IoVariable.Position, null, Const(0));
                Operand y = this.Load(StorageKind.Output, IoVariable.Position, null, Const(1));
                Operand xScale = this.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.ViewportInverse), Const(0));
                Operand yScale = this.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.ViewportInverse), Const(1));
                Operand negativeOne = ConstF(-1.0f);

                this.Store(StorageKind.Output, IoVariable.Position, null, Const(0), this.FPFusedMultiplyAdd(x, xScale, negativeOne));
                this.Store(StorageKind.Output, IoVariable.Position, null, Const(1), this.FPFusedMultiplyAdd(y, yScale, negativeOne));
            }

            // Depth range -1..1 on a host that only has 0..1: z = z * 0.5 + w * 0.5.
            if (Definitions.DepthMode && !GpuAccessor.QueryHostSupportsDepthClipControl())
            {
                Operand z = this.Load(StorageKind.Output, IoVariable.Position, null, Const(2));
                Operand w = this.Load(StorageKind.Output, IoVariable.Position, null, Const(3));
                Operand halfW = this.FPMultiply(w, ConstF(0.5f));

                this.Store(StorageKind.Output, IoVariable.Position, null, Const(2), this.FPFusedMultiplyAdd(z, ConstF(0.5f), halfW));
            }
        }

        /// <summary>
        /// Writes each captured output to its feedback buffer (a storage buffer here) at the vertex's place: the buffer's
        /// offset plus (instance * vertex count + vertex) * stride.
        /// </summary>
        private void WriteEmulatedTransformFeedback()
        {
            Operand vertexCount = this.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.TfeVertexCount));

            for (int tfbIndex = 0; tfbIndex < ResourceReservations.TfeBuffersCount; tfbIndex++)
            {
                ReadOnlySpan<byte> locations = GpuAccessor.QueryTransformFeedbackVaryingLocations(tfbIndex);
                int stride = GpuAccessor.QueryTransformFeedbackStride(tfbIndex);

                Operand baseOffset = this.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.TfeOffset), Const(tfbIndex));
                Operand baseVertex = this.Load(StorageKind.Input, IoVariable.BaseVertex);
                Operand baseInstance = this.Load(StorageKind.Input, IoVariable.BaseInstance);
                Operand vertexIndex = this.Load(StorageKind.Input, IoVariable.VertexIndex);
                Operand instanceIndex = this.Load(StorageKind.Input, IoVariable.InstanceIndex);

                Operand outputVertexOffset = this.ISubtract(vertexIndex, baseVertex);
                Operand outputInstanceOffset = this.ISubtract(instanceIndex, baseInstance);

                Operand outputBaseVertex = this.IMultiply(outputInstanceOffset, vertexCount);

                Operand vertexOffset = this.IMultiply(this.IAdd(outputBaseVertex, outputVertexOffset), Const(stride / 4));
                baseOffset = this.IAdd(baseOffset, vertexOffset);

                for (int j = 0; j < locations.Length; j++)
                {
                    byte location = locations[j];
                    if (location == 0xff)
                    {
                        continue;
                    }

                    Operand offset = this.IAdd(baseOffset, Const(j));
                    Operand value = Instructions.AttributeMap.GenerateAttributeLoad(this, null, location * 4, isOutput: true, isPerPatch: false);

                    int binding = ResourceManager.Reservations.GetTfeBufferStorageBufferBinding(tfbIndex);

                    this.Store(StorageKind.StorageBuffer, binding, Const(0), offset, value);
                }
            }
        }

        /// <summary>The vertex epilogue, keeping copies of the position components it changes (null when it does not).</summary>
        public void PrepareForVertexReturn(out Operand oldXLocal, out Operand oldYLocal, out Operand oldZLocal)
        {
            if (Definitions.ViewportTransformDisable)
            {
                oldXLocal = Local();
                this.Copy(oldXLocal, this.Load(StorageKind.Output, IoVariable.Position, null, Const(0)));
                oldYLocal = Local();
                this.Copy(oldYLocal, this.Load(StorageKind.Output, IoVariable.Position, null, Const(1)));
            }
            else
            {
                oldXLocal = null;
                oldYLocal = null;
            }

            if (Definitions.DepthMode && !GpuAccessor.QueryHostSupportsDepthClipControl())
            {
                oldZLocal = Local();
                this.Copy(oldZLocal, this.Load(StorageKind.Output, IoVariable.Position, null, Const(2)));
            }
            else
            {
                oldZLocal = null;
            }

            PrepareForVertexReturn();
        }

        // ---- epilogue --------------------------------------------------------------------------------------------------

        /// <summary>The stage epilogue before a return from main. False when the fragment shader always discards (alpha test Never).</summary>
        public bool PrepareForReturn()
        {
            if (IsNonMain)
            {
                return true;
            }

            if (Definitions.LastInVertexPipeline &&
                (Definitions.Stage == ShaderStage.Vertex || Definitions.Stage == ShaderStage.TessellationEvaluation) &&
                (TranslatorContext.Options.Flags & TranslationFlags.VertexA) == 0)
            {
                PrepareForVertexReturn();
            }
            else if (Definitions.Stage == ShaderStage.Geometry)
            {
                if (Definitions.GpPassthrough && !GpuAccessor.QueryHostSupportsGeometryShaderPassthrough())
                {
                    EmitPassthroughPrimitive();
                }
            }
            else if (Definitions.Stage == ShaderStage.Fragment)
            {
                if (!EmitFragmentOutputs())
                {
                    return false;
                }
            }

            if (VertexAsCompute)
            {
                if (TranslatorContext.Stage == ShaderStage.Vertex)
                {
                    WriteVertexAsComputeOutput();
                }
                else if (TranslatorContext.Stage == ShaderStage.Geometry)
                {
                    PadGeometryIndexBuffer();
                }
            }

            return true;
        }

        /// <summary>
        /// Passthrough geometry shader on a host without it: emit the input primitive's vertices (skipping adjacent ones)
        /// with their positions and the attributes the next stage reads that this stage does not write.
        /// </summary>
        private void EmitPassthroughPrimitive()
        {
            InputTopology topology = Definitions.InputTopology;

            (int inputStart, int inputEnd, int inputStep) = topology switch
            {
                InputTopology.LinesAdjacency => (1, 3, 1),
                InputTopology.TrianglesAdjacency => (0, 6, 2),
                _ => (0, topology.InputVertexCountNoAdjacency, 1),
            };

            for (int primIndex = inputStart; primIndex < inputEnd; primIndex += inputStep)
            {
                CopyInputVector(IoVariable.Position, null, primIndex);

                for (int attributes = TranslatorContext.AttributeUsage.PassthroughAttributes; attributes != 0; attributes &= ~(1 << BitOperations.TrailingZeroCount(attributes)))
                {
                    CopyInputVector(IoVariable.UserDefined, BitOperations.TrailingZeroCount(attributes), primIndex);
                }

                this.EmitVertex();
            }

            this.EndPrimitive();
        }

        /// <summary>Loads x, y, z, w of an input vertex's position (location null) or user attribute, then stores them as outputs.</summary>
        private void CopyInputVector(IoVariable variable, int? location, int primIndex)
        {
            Operand[] values = new Operand[4];

            for (int c = 0; c < 4; c++)
            {
                values[c] = location is int l
                    ? this.Load(StorageKind.Input, variable, Const(l), Const(primIndex), Const(c))
                    : this.Load(StorageKind.Input, variable, Const(primIndex), Const(c));
            }

            for (int c = 0; c < 4; c++)
            {
                if (location is int l)
                {
                    this.Store(StorageKind.Output, variable, null, Const(l), Const(c), values[c]);
                }
                else
                {
                    this.Store(StorageKind.Output, variable, null, Const(c), values[c]);
                }
            }
        }

        // ---- epilogue: fragment ------------------------------------------------------------------------------------------

        private bool EmitFragmentOutputs()
        {
            GenerateAlphaToCoverageDitherDiscard();

            bool supportsBgra = GpuAccessor.QueryHostSupportsBgraFormat();

            if (Definitions.OmapDepth)
            {
                Operand src = Register(TranslatorContext.GetDepthRegister(), RegisterType.Gpr);

                this.Store(StorageKind.Output, IoVariable.FragmentOutputDepth, null, src);
            }

            AlphaTestOp alphaTestOp = Definitions.AlphaTestCompare;

            if (alphaTestOp == AlphaTestOp.Never)
            {
                // Nothing is written if the test always fails.
                this.Discard();
                return false;
            }

            if (alphaTestOp != AlphaTestOp.Always && (Definitions.OmapTargets & 8) != 0)
            {
                EmitAlphaTest(alphaTestOp);
            }

            // Colour outputs come from consecutive registers, four per enabled render target (only its written components).
            int regIndexBase = 0;

            for (int rtIndex = 0; rtIndex < 8; rtIndex++)
            {
                for (int component = 0; component < 4; component++)
                {
                    if ((Definitions.OmapTargets & (1 << (rtIndex * 4 + component))) == 0)
                    {
                        continue;
                    }

                    Operand src = Register(regIndexBase + component, RegisterType.Gpr);

                    // Red/blue swap for BGRA targets, decided at run time from the support buffer (the host has no BGRA formats).
                    if (!supportsBgra && (component == 0 || component == 2))
                    {
                        Operand isBgra = this.Load(StorageKind.ConstantBuffer, SupportBuffer.Binding, Const((int)SupportBufferField.FragmentIsBgra), Const(rtIndex));

                        Operand lblIsBgra = Label();
                        Operand lblEnd = Label();

                        this.BranchIfTrue(lblIsBgra, isBgra);

                        this.Store(StorageKind.Output, IoVariable.FragmentOutputColor, null, Const(rtIndex), Const(component), src);
                        this.Branch(lblEnd);

                        MarkLabel(lblIsBgra);

                        this.Store(StorageKind.Output, IoVariable.FragmentOutputColor, null, Const(rtIndex), Const(2 - component), src);

                        MarkLabel(lblEnd);
                    }
                    else
                    {
                        this.Store(StorageKind.Output, IoVariable.FragmentOutputColor, null, Const(rtIndex), Const(component), src);
                    }
                }

                if ((Definitions.OmapTargets & (0xf << (rtIndex * 4))) != 0)
                {
                    regIndexBase += 4;
                }
            }

            return true;
        }

        /// <summary>Discards unless the alpha of render target 0 (R3) passes the comparison with the reference.</summary>
        private void EmitAlphaTest(AlphaTestOp alphaTestOp)
        {
            Instruction comparator = alphaTestOp switch
            {
                AlphaTestOp.Equal => Instruction.CompareEqual,
                AlphaTestOp.Greater => Instruction.CompareGreater,
                AlphaTestOp.GreaterOrEqual => Instruction.CompareGreaterOrEqual,
                AlphaTestOp.Less => Instruction.CompareLess,
                AlphaTestOp.LessOrEqual => Instruction.CompareLessOrEqual,
                AlphaTestOp.NotEqual => Instruction.CompareNotEqual,
                _ => 0,
            };

            Debug.Assert(comparator != 0, $"Invalid alpha test operation \"{alphaTestOp}\".");

            Operand alpha = Register(3, RegisterType.Gpr);
            Operand alphaRef = ConstF(Definitions.AlphaTestReference);
            Operand alphaPass = Add(Instruction.FP32 | comparator, Local(), alpha, alphaRef);
            Operand alphaPassLabel = Label();

            this.BranchIfTrue(alphaPassLabel, alphaPass);
            this.Discard();
            this.MarkLabel(alphaPassLabel);
        }

        /// <summary>
        /// Alpha to coverage with dithering, done in the shader: discards the pixel unless its bit in a 4x2 dither table
        /// (alpha quantized to 0..7, by pixel x and y parity) is set. Nothing when off or when alpha is not written.
        /// </summary>
        private void GenerateAlphaToCoverageDitherDiscard()
        {
            if (!Definitions.AlphaToCoverageDitherEnable || (Definitions.OmapTargets & 8) == 0)
            {
                return;
            }

            // 11 11 11 10 10 10 10 00
            // 11 01 01 01 01 00 00 00
            Operand ditherMask = Const(unchecked((int)0xfbb99110u));

            Operand fragCoordX = this.Load(StorageKind.Input, IoVariable.FragmentCoord, null, Const(0));
            Operand fragCoordY = this.Load(StorageKind.Input, IoVariable.FragmentCoord, null, Const(1));

            Operand x = this.BitwiseAnd(this.FP32ConvertToU32(fragCoordX), Const(1));
            Operand y = this.BitwiseAnd(this.FP32ConvertToU32(fragCoordY), Const(1));
            Operand xy = this.BitwiseOr(x, this.ShiftLeft(y, Const(1)));

            Operand alpha = Register(3, RegisterType.Gpr);
            Operand scaledAlpha = this.FPMultiply(this.FPSaturate(alpha), ConstF(8));
            Operand quantizedAlpha = this.IMinimumU32(this.FP32ConvertToU32(scaledAlpha), Const(7));
            Operand shift = this.BitwiseOr(this.ShiftLeft(quantizedAlpha, Const(2)), xy);
            Operand opaque = this.BitwiseAnd(this.ShiftRightU32(ditherMask, shift), Const(1));

            Operand a2cDitherEndLabel = Label();

            this.BranchIfTrue(a2cDitherEndLabel, opaque);
            this.Discard();
            this.MarkLabel(a2cDitherEndLabel);
        }

        // ---- epilogue: vertex and geometry as compute --------------------------------------------------------------------

        /// <summary>Copies the vertex (built in local memory) to the vertex output buffer at (instance * vertex count + vertex) * stride.</summary>
        private void WriteVertexAsComputeOutput()
        {
            int vertexInfoCbBinding = ResourceManager.Reservations.VertexInfoConstantBufferBinding;
            int vertexOutputSbBinding = ResourceManager.Reservations.VertexOutputStorageBufferBinding;
            int stride = ResourceManager.Reservations.OutputSizePerInvocation;

            Operand vertexCount = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(0));

            Operand outputVertexOffset = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(0));
            Operand outputInstanceOffset = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(1));

            Operand outputBaseVertex = this.IMultiply(outputInstanceOffset, vertexCount);

            Operand baseOffset = this.IMultiply(this.IAdd(outputBaseVertex, outputVertexOffset), Const(stride));

            for (int offset = 0; offset < stride; offset++)
            {
                Operand vertexOffset = this.IAdd(baseOffset, Const(offset));
                Operand value = this.Load(StorageKind.LocalMemory, ResourceManager.LocalVertexDataMemoryId, Const(offset));

                this.Store(StorageKind.StorageBuffer, vertexOutputSbBinding, Const(0), vertexOffset, value);
            }
        }

        /// <summary>Fills the rest of this invocation's index buffer range with restart indices (-1).</summary>
        private void PadGeometryIndexBuffer()
        {
            Operand lblLoopHead = Label();
            Operand lblExit = Label();

            this.MarkLabel(lblLoopHead);

            Operand writtenIndices = this.Load(StorageKind.LocalMemory, ResourceManager.LocalGeometryOutputIndexCountMemoryId);

            int maxIndicesPerPrimitiveInvocation = Definitions.GetGeometryOutputIndexBufferStridePerInstance();
            int maxIndicesPerPrimitive = maxIndicesPerPrimitiveInvocation * Definitions.ThreadsPerInputPrimitive;

            this.BranchIfTrue(lblExit, this.ICompareGreaterOrEqualUnsigned(writtenIndices, Const(maxIndicesPerPrimitiveInvocation)));

            int vertexInfoCbBinding = ResourceManager.Reservations.VertexInfoConstantBufferBinding;

            Operand primitiveIndex = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(0));
            Operand instanceIndex = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(1));
            Operand invocationId = this.Load(StorageKind.Input, IoVariable.GlobalId, Const(2));
            Operand vertexCount = this.Load(StorageKind.ConstantBuffer, vertexInfoCbBinding, Const((int)VertexInfoBufferField.VertexCounts), Const(0));
            Operand primitiveId = this.IAdd(this.IMultiply(instanceIndex, vertexCount), primitiveIndex);
            Operand ibOffset = this.IMultiply(primitiveId, Const(maxIndicesPerPrimitive));
            ibOffset = this.IAdd(ibOffset, this.IMultiply(invocationId, Const(maxIndicesPerPrimitiveInvocation)));
            ibOffset = this.IAdd(ibOffset, writtenIndices);

            this.Store(StorageKind.StorageBuffer, ResourceManager.Reservations.GeometryIndexOutputStorageBufferBinding, Const(0), ibOffset, Const(-1));
            this.Store(StorageKind.LocalMemory, ResourceManager.LocalGeometryOutputIndexCountMemoryId, this.IAdd(writtenIndices, Const(1)));

            this.Branch(lblLoopHead);

            this.MarkLabel(lblExit);
        }
    }
}
