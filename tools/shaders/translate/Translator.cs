// The translator's entry point and its first half: CreateContext decodes a Maxwell program (reading the shader header
// for graphics stages, the work group for compute, and the transform feedback layout) into a TranslatorContext;
// EmitShader turns the decoded functions into IR, one emitter context per function, with the output initialization at
// the start of main and, per instruction, the predicate check as a branch around it. TranslatorContext.cs does the rest
// (CFG, SSA, passes, structurizer, back end).
//
// Derived from Ryujinx's Translation/Translator (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results:
// the same gpu accessor queries in the same order, function ids by address, the same initialization stores and branches.
// Public API (the harness calls CreateContext), so its name and namespace stay.

using Nx.Shaders.Passes;
using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System;
using System.Linq;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Translation
{
    public static class Translator
    {
        private const int ThreadsPerWarp = 32;
        private const int HeaderSize = 0x50;

        /// <summary>The words of transform feedback state: 0xc0 output words (attribute space up to 0x300 bytes).</summary>
        private const int TransformFeedbackWords = 0xc0;

        /// <summary>One function's IR, as emitted.</summary>
        internal readonly struct FunctionCode
        {
            public Operation[] Code { get; }

            public FunctionCode(Operation[] code)
            {
                Code = code;
            }
        }

        /// <summary>Decodes the program at address (its header first, for graphics stages).</summary>
        public static TranslatorContext CreateContext(ulong address, IGpuAccessor gpuAccessor, TranslationOptions options)
        {
            bool compute = options.Flags.HasFlag(TranslationFlags.Compute);
            int localMemorySize;
            ShaderDefinitions definitions;
            DecodedProgram program;

            if (compute)
            {
                definitions = new ShaderDefinitions(
                    ShaderStage.Compute,
                    gpuAccessor.QueryComputeLocalSizeX(),
                    gpuAccessor.QueryComputeLocalSizeY(),
                    gpuAccessor.QueryComputeLocalSizeZ());
                localMemorySize = gpuAccessor.QueryComputeLocalMemorySize();

                program = Decoder.Decode(definitions, gpuAccessor, address);
            }
            else
            {
                ShaderHeader header = new(gpuAccessor, address);

                definitions = CreateGraphicsDefinitions(gpuAccessor, header);
                // Call-return stack space is per warp in the header.
                localMemorySize = header.ShaderLocalMemoryLowSize + header.ShaderLocalMemoryHighSize + (header.ShaderLocalMemoryCrsSize / ThreadsPerWarp);

                program = Decoder.Decode(definitions, gpuAccessor, address + HeaderSize);
            }

            ulong maxEndAddress = 0;

            foreach (DecodedFunction function in program)
            {
                foreach (Block block in function.Blocks)
                {
                    maxEndAddress = Math.Max(maxEndAddress, block.EndAddress);
                }
            }

            int size = (int)maxEndAddress + (compute ? 0 : HeaderSize);

            return new TranslatorContext(address, size, localMemorySize, definitions, gpuAccessor, options, program);
        }

        private static ShaderDefinitions CreateGraphicsDefinitions(IGpuAccessor gpuAccessor, ShaderHeader header)
        {
            TransformFeedbackOutput[] transformFeedbackOutputs = GetTransformFeedbackOutputs(gpuAccessor, out ulong transformFeedbackVecMap);

            return new ShaderDefinitions(
                header.Stage,
                gpuAccessor.QueryGraphicsState(),
                header.Stage == ShaderStage.Geometry && header.GpPassthrough,
                header.ThreadsPerInputPrimitive,
                header.OutputTopology,
                header.MaxOutputVertexCount,
                header.ImapTypes,
                header.OmapTargets,
                header.OmapSampleMask,
                header.OmapDepth,
                gpuAccessor.QueryHostSupportsScaledVertexFormats(),
                transformFeedbackVecMap,
                transformFeedbackOutputs);
        }

        /// <summary>
        /// Where each output word is captured (buffer, offset, stride) when transform feedback is on and the host has it;
        /// null otherwise. vecMap has a bit per 4-word attribute with a captured word. Also used by the Ampere front end.
        /// </summary>
        internal static TransformFeedbackOutput[] GetTransformFeedbackOutputs(IGpuAccessor gpuAccessor, out ulong transformFeedbackVecMap)
        {
            transformFeedbackVecMap = 0UL;

            if (!gpuAccessor.QueryTransformFeedbackEnabled() || !gpuAccessor.QueryHostSupportsTransformFeedback())
            {
                return null;
            }

            TransformFeedbackOutput[] outputs = new TransformFeedbackOutput[TransformFeedbackWords];

            for (int tfbIndex = 0; tfbIndex < 4; tfbIndex++)
            {
                ReadOnlySpan<byte> locations = gpuAccessor.QueryTransformFeedbackVaryingLocations(tfbIndex);
                int stride = gpuAccessor.QueryTransformFeedbackStride(tfbIndex);

                // locations[i] is the output word written at byte i * 4 of the buffer's vertex.
                for (int i = 0; i < locations.Length; i++)
                {
                    byte wordOffset = locations[i];

                    if (wordOffset < TransformFeedbackWords)
                    {
                        outputs[wordOffset] = new TransformFeedbackOutput(tfbIndex, i * 4, stride);
                        transformFeedbackVecMap |= 1UL << (wordOffset / 4);
                    }
                }
            }

            return outputs;
        }

        /// <summary>
        /// Emits every function of the program to IR: main first, then the called functions by address (ids given here).
        /// With initializeOutputs, main starts with the output initialization; initializationOperations is its length.
        /// </summary>
        internal static FunctionCode[] EmitShader(
            TranslatorContext translatorContext,
            ResourceManager resourceManager,
            DecodedProgram program,
            bool vertexAsCompute,
            bool initializeOutputs,
            out int initializationOperations)
        {
            initializationOperations = 0;

            FunctionMatch.RunPass(program);

            foreach (DecodedFunction function in program.Where(x => !x.IsCompilerGenerated).OrderBy(x => x.Address))
            {
                program.AddFunctionAndSetId(function);
            }

            FunctionCode[] functions = new FunctionCode[program.FunctionsWithIdCount];

            for (int index = 0; index < functions.Length; index++)
            {
                EmitterContext context = new(translatorContext, resourceManager, program, vertexAsCompute, index != 0);

                if (initializeOutputs && index == 0)
                {
                    EmitOutputsInitialization(context, translatorContext.AttributeUsage, translatorContext.GpuAccessor, translatorContext.Stage);
                    initializationOperations = context.OperationsCount;
                }

                foreach (Block block in program.GetFunctionById(index).Blocks)
                {
                    context.CurrBlock = block;
                    context.EnterBlock(block.Address);

                    EmitOps(context, block);
                }

                functions[index] = new FunctionCode(context.GetOperations());
            }

            return functions;
        }

        // ---- output initialization ---------------------------------------------------------------------------------------

        /// <summary>
        /// Gives outputs the next stage reads a defined value (0, w = 1) before the program runs, in case it does not write
        /// them: position and clip distances of vertex shaders, the user attribute components the next stage reads (except
        /// passthrough ones), its per-patch inputs, and the free locations fixed function attributes go to. Fragment shaders
        /// only initialize their four colour outputs of the second source with dual source blending; compute nothing.
        /// </summary>
        private static void EmitOutputsInitialization(EmitterContext context, AttributeUsage attributeUsage, IGpuAccessor gpuAccessor, ShaderStage stage)
        {
            if (stage == ShaderStage.Compute)
            {
                return;
            }

            if (stage == ShaderStage.Fragment)
            {
                if (gpuAccessor.QueryGraphicsState().DualSourceBlendEnable)
                {
                    for (int i = 0; i < 4; i++)
                    {
                        context.Store(StorageKind.Output, IoVariable.FragmentOutputColor, null, Const(1), Const(i), ConstF(0));
                    }
                }

                return;
            }

            if (stage == ShaderStage.Vertex)
            {
                for (int c = 0; c < 4; c++)
                {
                    context.Store(StorageKind.Output, IoVariable.Position, null, Const(c), ConstF(c == 3 ? 1f : 0f));
                }

                if (context.Program.ClipDistancesWritten != 0)
                {
                    for (int i = 0; i < 8; i++)
                    {
                        context.Store(StorageKind.Output, IoVariable.ClipDistance, null, Const(i), ConstF(0f));
                    }
                }
            }

            AttributeUsage usage = context.TranslatorContext.AttributeUsage;

            for (UInt128 components = usage.NextInputAttributesComponents; components != UInt128.Zero; )
            {
                int index = (int)UInt128.TrailingZeroCount(components);
                int vecIndex = index / 4;

                components &= ~(UInt128.One << index);

                // Passthrough attributes are written by the passthrough itself.
                if ((usage.PassthroughAttributes & (1 << vecIndex)) == 0)
                {
                    InitializeOutputComponent(context, vecIndex, index & 3, perPatch: false);
                }
            }

            if (usage.NextUsedInputAttributesPerPatch != null)
            {
                foreach (int vecIndex in usage.NextUsedInputAttributesPerPatch.Order())
                {
                    InitializeOutput(context, vecIndex, perPatch: true);
                }
            }

            if (attributeUsage.NextUsesFixedFuncAttributes)
            {
                // Layer is the first fixed function attribute; it is only an output here if the host can write it from
                // vertex or tessellation shaders. Then 4 more (colours, fog) and the texture coordinates.
                int fixedStartAttr = gpuAccessor.QueryHostSupportsLayerVertexTessellation() ? 0 : 1;

                for (int i = fixedStartAttr; i < fixedStartAttr + 5 + AttributeConsts.TexCoordCount; i++)
                {
                    int index = attributeUsage.GetFreeUserAttribute(isOutput: true, i);
                    if (index < 0)
                    {
                        break;
                    }

                    InitializeOutput(context, index, perPatch: false);
                }
            }
        }

        private static void InitializeOutput(EmitterContext context, int location, bool perPatch)
        {
            for (int c = 0; c < 4; c++)
            {
                InitializeOutputComponent(context, location, c, perPatch);
            }
        }

        /// <summary>One user attribute output component := 0 (w := 1), for this invocation's vertex in tessellation control shaders.</summary>
        private static void InitializeOutputComponent(EmitterContext context, int location, int c, bool perPatch)
        {
            StorageKind storageKind = perPatch ? StorageKind.OutputPerPatch : StorageKind.Output;
            bool perInvocation = context.TranslatorContext.Definitions.Stage == ShaderStage.TessellationControl && !perPatch;
            Operand value() => ConstF(c == 3 ? 1f : 0f);

            if (context.TranslatorContext.Definitions.OaIndexing)
            {
                // Indexed outputs are one array: element location * 4 + component.
                Operand invocationId = perInvocation ? context.Load(StorageKind.Input, IoVariable.InvocationId) : null;

                context.Store(storageKind, IoVariable.UserDefined, invocationId, Const(location * 4 + c), value());
            }
            else if (perInvocation)
            {
                Operand invocationId = context.Load(StorageKind.Input, IoVariable.InvocationId);

                context.Store(storageKind, IoVariable.UserDefined, Const(location), invocationId, Const(c), value());
            }
            else
            {
                context.Store(storageKind, IoVariable.UserDefined, null, Const(location), Const(c), value());
            }
        }

        // ---- instructions ------------------------------------------------------------------------------------------------

        /// <summary>
        /// Emits a block's instructions. A predicated instruction is skipped by a branch on its predicate (to the next
        /// block when it is the block's last, else to a label after it). Never-executed (@!PT) instructions are dropped;
        /// branches, and SYNC/BRK with a single target, take the predicate themselves.
        /// </summary>
        private static void EmitOps(EmitterContext context, Block block)
        {
            for (int opIndex = 0; opIndex < block.OpCodes.Count; opIndex++)
            {
                InstOp op = block.OpCodes[opIndex];

                if (context.TranslatorContext.Options.Flags.HasFlag(TranslationFlags.DebugMode))
                {
                    EmitDebugComment(context, op);
                }

                InstConditional opConditional = new(op.RawOpCode);

                bool noPred = op.Props.HasFlag(InstProps.NoPred);
                if (!noPred && opConditional.Pred == RegisterConsts.PredicateTrueIndex && opConditional.PredInv)
                {
                    continue;
                }

                if (Decoder.IsPopBranch(op.Name))
                {
                    noPred = block.SyncTargets.Count <= 1;
                }
                else if (op.Name == InstName.Bra)
                {
                    noPred = true;
                }

                Operand predSkipLbl = null;

                if (opConditional.Pred != RegisterConsts.PredicateTrueIndex && !noPred)
                {
                    Operand label;

                    if (opIndex == block.OpCodes.Count - 1 && block.HasNext())
                    {
                        label = context.GetLabel(block.Successors[0].Address);
                    }
                    else
                    {
                        label = Label();
                        predSkipLbl = label;
                    }

                    Operand pred = Register(opConditional.Pred, RegisterType.Predicate);

                    if (opConditional.PredInv)
                    {
                        context.BranchIfTrue(label, pred);
                    }
                    else
                    {
                        context.BranchIfFalse(label, pred);
                    }
                }

                context.CurrOp = op;

                op.Emitter?.Invoke(context);

                if (predSkipLbl != null)
                {
                    context.MarkLabel(predSkipLbl);
                }
            }
        }

        /// <summary>Debug mode: a comment with the instruction's address, encoding and name (logged when it does not decode).</summary>
        private static void EmitDebugComment(EmitterContext context, InstOp op)
        {
            string instName;

            if (op.Emitter != null)
            {
                instName = op.Name.ToString();
            }
            else
            {
                instName = "???";

                context.TranslatorContext.GpuAccessor.Log($"Invalid instruction at 0x{op.Address:X6} (0x{op.RawOpCode:X16}).");
            }

            context.Add(new CommentNode($"0x{op.Address:X6}: 0x{op.RawOpCode:X16} {instName}"));
        }
    }
}
