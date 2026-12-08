// One decoded program on its way to a shader: the translator's second half. Translate emits the IR (Translator.cs),
// builds each function's CFG, finds the arguments of called functions, puts each function in SSA form and runs the
// optimizer and transforms on it, then structurizes the functions and generates SPIR-V. It also holds what
// the caller sets between stages before translating (the next stage, for unused outputs and passthrough attributes;
// whether this is the last vertex-pipeline stage; the vertex stage of geometry as compute), merges a VertexA program
// into its VertexB, and declares the resources the translator itself adds (transform feedback buffers, vertex and
// geometry as compute buffers). The generated passthrough shaders are in GeneratedShaders.cs.
//
// Derived from Ryujinx's Translation/TranslatorContext and Translation/TransformContext (MIT, Copyright (c) Ryujinx Team
// and Contributors) with the same results: the same pipeline order (functions in id order, passes in the same order), the
// same resource registrations in the same order, and the same gpu accessor queries. Public API (the harness and the
// Ampere front end), so its name and namespace stay.

using Nx.Shaders.Passes;
using Ryujinx.Graphics.Shader.CodeGen;
using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System;
using System.Collections.Generic;
using System.Numerics;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;
using static Ryujinx.Graphics.Shader.Translation.Translator;

namespace Ryujinx.Graphics.Shader.Translation
{
    /// <summary>What the optimizer and transforms get for one function.</summary>
    readonly ref struct TransformContext
    {
        public readonly HelperFunctionManager Hfm;
        public readonly BasicBlock[] Blocks;
        public readonly ShaderDefinitions Definitions;
        public readonly ResourceManager ResourceManager;
        public readonly IGpuAccessor GpuAccessor;
        public readonly TargetApi TargetApi;
        public readonly TargetLanguage TargetLanguage;
        public readonly ShaderStage Stage;
        public readonly ref FeatureFlags UsedFeatures;   // the program's, which transforms may add to

        public TransformContext(
            HelperFunctionManager hfm,
            BasicBlock[] blocks,
            ShaderDefinitions definitions,
            ResourceManager resourceManager,
            IGpuAccessor gpuAccessor,
            TargetApi targetApi,
            TargetLanguage targetLanguage,
            ShaderStage stage,
            ref FeatureFlags usedFeatures)
        {
            Hfm = hfm;
            Blocks = blocks;
            Definitions = definitions;
            ResourceManager = resourceManager;
            GpuAccessor = gpuAccessor;
            TargetApi = targetApi;
            TargetLanguage = targetLanguage;
            Stage = stage;
            UsedFeatures = ref usedFeatures;
        }
    }

    public partial class TranslatorContext
    {
        private readonly DecodedProgram _program;
        private readonly int _localMemorySize;

        /// <summary>For geometry as compute: what the vertex stage writes (all user attributes until set).</summary>
        private IoUsage _vertexOutput;

        public ulong Address { get; }
        public int Size { get; }
        public int Cb1DataSize => _program.Cb1DataSize;

        internal AttributeUsage AttributeUsage => _program.AttributeUsage;

        internal ShaderDefinitions Definitions { get; }

        public ShaderStage Stage => Definitions.Stage;

        internal IGpuAccessor GpuAccessor { get; }

        internal TranslationOptions Options { get; }

        private bool IsTransformFeedbackEmulated => !GpuAccessor.QueryHostSupportsTransformFeedback() && GpuAccessor.QueryTransformFeedbackEnabled();

        public bool HasStore => _program.UsedFeatures.HasFlag(FeatureFlags.Store) || (IsTransformFeedbackEmulated && Definitions.LastInVertexPipeline);

        public bool LayerOutputWritten { get; private set; }
        public int LayerOutputAttribute { get; private set; }

        internal TranslatorContext(
            ulong address,
            int size,
            int localMemorySize,
            ShaderDefinitions definitions,
            IGpuAccessor gpuAccessor,
            TranslationOptions options,
            DecodedProgram program)
        {
            Address = address;
            Size = size;
            _program = program;
            _localMemorySize = localMemorySize;
            _vertexOutput = new IoUsage(FeatureFlags.None, 0, -1);
            Definitions = definitions;
            GpuAccessor = gpuAccessor;
            Options = options;
        }

        // ---- set by the caller before translating ------------------------------------------------------------------------

        /// <summary>The depth output register: two after the last colour output register.</summary>
        internal int GetDepthRegister()
        {
            return BitOperations.PopCount((uint)Definitions.OmapTargets) + 1;
        }

        public void SetLayerOutputAttribute(int attr)
        {
            LayerOutputWritten = true;
            LayerOutputAttribute = attr;
        }

        public void SetLastInVertexPipeline()
        {
            Definitions.LastInVertexPipeline = true;
        }

        public void SetNextStage(TranslatorContext nextStage)
        {
            AttributeUsage.MergeFromNextStage(
                Definitions.GpPassthrough,
                nextStage._program.UsedFeatures.HasFlag(FeatureFlags.FixedFuncAttr),
                nextStage.AttributeUsage);

            // A passthrough geometry shader cannot change any output, so the stage before it stays the last one that can.
            if (nextStage.Definitions.Stage != ShaderStage.Fragment &&
                (nextStage.Definitions.Stage != ShaderStage.Geometry || !nextStage.Definitions.GpPassthrough))
            {
                Definitions.LastInVertexPipeline = false;
            }
        }

        public void SetVertexOutputMapForGeometryAsCompute(TranslatorContext vertexContext)
        {
            _vertexOutput = vertexContext._program.GetIoUsage();
        }

        // ---- translation -------------------------------------------------------------------------------------------------

        public ShaderProgram Translate(bool asCompute = false)
        {
            ResourceManager resourceManager = CreateResourceManager(asCompute);

            resourceManager.SetCurrentLocalMemory(_localMemorySize, _program.UsedFeatures.HasFlag(FeatureFlags.LocalMemory));

            if (Stage == ShaderStage.Compute)
            {
                bool usesSharedMemory = _program.UsedFeatures.HasFlag(FeatureFlags.SharedMemory);

                resourceManager.SetCurrentSharedMemory(GpuAccessor.QueryComputeSharedMemorySize(), usesSharedMemory);
            }

            FunctionCode[] code = EmitShader(this, resourceManager, _program, asCompute, initializeOutputs: true, out _);

            return Translate(code, resourceManager, _program.UsedFeatures, _program.ClipDistancesWritten, asCompute);
        }

        /// <summary>
        /// Translates this program (VertexB) with the VertexA program other run first, as one shader. Each program's local
        /// memory is declared before it is emitted.
        /// </summary>
        public ShaderProgram Translate(TranslatorContext other, bool asCompute = false)
        {
            ResourceManager resourceManager = CreateResourceManager(asCompute);

            resourceManager.SetCurrentLocalMemory(_localMemorySize, _program.UsedFeatures.HasFlag(FeatureFlags.LocalMemory));

            FunctionCode[] code = EmitShader(this, resourceManager, _program, asCompute, initializeOutputs: false, out _);

            resourceManager.SetCurrentLocalMemory(other._localMemorySize, other._program.UsedFeatures.HasFlag(FeatureFlags.LocalMemory));

            FunctionCode[] otherCode = EmitShader(other, resourceManager, other._program, asCompute, initializeOutputs: true, out int aStart);

            code = Combine(otherCode, code, aStart);

            return Translate(
                code,
                resourceManager,
                _program.UsedFeatures | other._program.UsedFeatures,
                (byte)(_program.ClipDistancesWritten | other._program.ClipDistancesWritten),
                asCompute);
        }

        /// <summary>
        /// Joins VertexA (a) and VertexB (b) into one main: a's user attribute stores become copies to temporaries and its
        /// returns branches to b's start; b's loads of those attributes read the temporaries. a's output initialization
        /// (its first aStart operations) is left out. The other functions follow, a's then b's.
        /// </summary>
        private static FunctionCode[] Combine(FunctionCode[] a, FunctionCode[] b, int aStart)
        {
            FunctionCode[] output = new FunctionCode[a.Length + b.Length - 1];

            List<Operation> ops = new(a.Length + b.Length);

            Operand[] temps = new Operand[AttributeConsts.UserAttributesCount * 4];

            Operand lblB = Label();

            for (int index = aStart; index < a[0].Code.Length; index++)
            {
                Operation operation = a[0].Code[index];

                if (IsUserDefinedAccess(operation, Instruction.Store))
                {
                    int tIndex = operation.GetSource(1).Value * 4 + operation.GetSource(2).Value;

                    Operand temp = temps[tIndex] ??= Local();

                    operation.Dest = temp;
                    operation.TurnIntoCopy(operation.GetSource(operation.SourcesCount - 1));
                }

                ops.Add(operation.Inst == Instruction.Return ? new Operation(Instruction.Branch, lblB) : operation);
            }

            ops.Add(new Operation(Instruction.MarkLabel, lblB));

            for (int index = 0; index < b[0].Code.Length; index++)
            {
                Operation operation = b[0].Code[index];

                if (IsUserDefinedAccess(operation, Instruction.Load))
                {
                    Operand temp = temps[operation.GetSource(1).Value * 4 + operation.GetSource(2).Value];

                    if (temp != null)
                    {
                        operation.TurnIntoCopy(temp);
                    }
                }

                ops.Add(operation);
            }

            output[0] = new FunctionCode(ops.ToArray());

            Array.Copy(a, 1, output, 1, a.Length - 1);
            Array.Copy(b, 1, output, a.Length, b.Length - 1);

            return output;
        }

        /// <summary>A load or store of a user attribute (location and component are taken to be constants).</summary>
        private static bool IsUserDefinedAccess(Operation operation, Instruction inst)
        {
            return operation.Inst == inst && (IoVariable)operation.GetSource(0).Value == IoVariable.UserDefined;
        }

        /// <summary>CFG, call arguments, SSA, optimizer and transforms per function, then the back end.</summary>
        private ShaderProgram Translate(FunctionCode[] functions, ResourceManager resourceManager, FeatureFlags usedFeatures, byte clipDistancesWritten, bool asCompute)
        {
            if (asCompute)
            {
                usedFeatures |= FeatureFlags.VtgAsCompute;
            }

            // Every function's CFG first, and the register arguments of the called ones (main, 0, has none), since calls
            // are fixed up with the callee's.
            ControlFlowGraph[] cfgs = new ControlFlowGraph[functions.Length];
            RegisterUsage.FunctionRegisterUsage[] frus = new RegisterUsage.FunctionRegisterUsage[functions.Length];

            for (int i = 0; i < functions.Length; i++)
            {
                cfgs[i] = ControlFlowGraph.Create(functions[i].Code);

                if (i != 0)
                {
                    frus[i] = RegisterUsage.RunPass(cfgs[i]);
                }
            }

            // Filled in as each function is done; helper functions the passes generate are added after them.
            List<Function> funcs = new(functions.Length);

            for (int i = 0; i < functions.Length; i++)
            {
                funcs.Add(null);
            }

            HelperFunctionManager hfm = new(funcs, Definitions.Stage);

            for (int i = 0; i < functions.Length; i++)
            {
                ControlFlowGraph cfg = cfgs[i];

                int inArgumentsCount = 0;
                int outArgumentsCount = 0;

                if (i != 0)
                {
                    inArgumentsCount = frus[i].InArguments.Length;
                    outArgumentsCount = frus[i].OutArguments.Length;
                }

                if (cfg.Blocks.Length != 0)
                {
                    RegisterUsage.FixupCalls(cfg.Blocks, frus);

                    Dominance.FindDominators(cfg);
                    Dominance.FindDominanceFrontiers(cfg.Blocks);

                    Ssa.Rename(cfg.Blocks);

                    TransformContext context = new(
                        hfm,
                        cfg.Blocks,
                        Definitions,
                        resourceManager,
                        GpuAccessor,
                        Options.TargetApi,
                        Options.TargetLanguage,
                        Definitions.Stage,
                        ref usedFeatures);

                    Optimizer.RunPass(context);
                    TransformPasses.RunPass(context);
                }

                funcs[i] = new Function(cfg.Blocks, $"fun{i}", false, inArgumentsCount, outArgumentsCount);
            }

            return Generate(
                funcs,
                AttributeUsage,
                GetDefinitions(asCompute),
                Definitions,
                resourceManager,
                usedFeatures,
                clipDistancesWritten);
        }

        /// <summary>
        /// Structurizes the functions and generates the shader. definitions are what the code is generated for (a compute
        /// stage for vertex/geometry as compute); originalDefinitions describe the program in its info.
        /// </summary>
        private ShaderProgram Generate(
            IReadOnlyList<Function> funcs,
            AttributeUsage attributeUsage,
            ShaderDefinitions definitions,
            ShaderDefinitions originalDefinitions,
            ResourceManager resourceManager,
            FeatureFlags usedFeatures,
            byte clipDistancesWritten)
        {
            StructuredProgramInfo sInfo = Nx.Shaders.Structure.Structurizer.Build(
                funcs,
                attributeUsage,
                definitions,
                resourceManager,
                Options.TargetLanguage,
                Options.Flags.HasFlag(TranslationFlags.DebugMode));

            int geometryVerticesPerPrimitive = Definitions.OutputTopology switch
            {
                OutputTopology.LineStrip => 2,
                OutputTopology.TriangleStrip => 3,
                _ => 1,
            };

            ShaderProgramInfo info = new(
                resourceManager.GetConstantBufferDescriptors(),
                resourceManager.GetStorageBufferDescriptors(),
                resourceManager.GetTextureDescriptors(),
                resourceManager.GetImageDescriptors(),
                originalDefinitions.Stage,
                geometryVerticesPerPrimitive,
                originalDefinitions.MaxOutputVertices,
                originalDefinitions.ThreadsPerInputPrimitive,
                usedFeatures.HasFlag(FeatureFlags.FragCoordXY),
                usedFeatures.HasFlag(FeatureFlags.InstanceId),
                usedFeatures.HasFlag(FeatureFlags.DrawParameters),
                usedFeatures.HasFlag(FeatureFlags.RtLayer),
                clipDistancesWritten,
                originalDefinitions.OmapTargets);

            HostCapabilities hostCapabilities = new(
                GpuAccessor.QueryHostReducedPrecision(),
                GpuAccessor.QueryHostSupportsFragmentShaderInterlock(),
                GpuAccessor.QueryHostSupportsFragmentShaderOrderingIntel(),
                GpuAccessor.QueryHostSupportsGeometryShaderPassthrough(),
                GpuAccessor.QueryHostSupportsShaderBallot(),
                GpuAccessor.QueryHostSupportsShaderBarrierDivergence(),
                GpuAccessor.QueryHostSupportsShaderFloat64(),
                GpuAccessor.QueryHostSupportsShaderNonUniformIndexing(),
                GpuAccessor.QueryHostSupportsTextureShadowLod(),
                GpuAccessor.QueryHostSupportsViewportMask());

            CodeGenParameters parameters = new(attributeUsage, definitions, resourceManager.Properties, hostCapabilities, GpuAccessor, Options.TargetApi);

            return Options.TargetLanguage switch
            {
                // The GLSL back end (Ryujinx's CodeGen/Glsl) is gone: for GLSL text, run spirv-cross --vulkan-semantics on the SPIR-V.
                TargetLanguage.Glsl => throw new NotSupportedException("GLSL output was removed; translate to SPIR-V and use spirv-cross --vulkan-semantics"),
                TargetLanguage.Spirv => new ShaderProgram(info, TargetLanguage.Spirv, Nx.Shaders.Backend.SpirvBackend.Generate(sInfo, parameters)),
                _ => throw new NotImplementedException(Options.TargetLanguage.ToString()),
            };
        }

        private ShaderDefinitions GetDefinitions(bool vertexAsCompute)
        {
            return vertexAsCompute ? new ShaderDefinitions(ShaderStage.Compute, 32, 32, 1) : Definitions;
        }

        // ---- resources the translator adds -------------------------------------------------------------------------------

        /// <summary>
        /// A resource manager with the translator's own buffers declared: the transform feedback storage buffers when
        /// emulated; for vertex/geometry as compute, the vertex info constant buffer, the vertex output buffer, the index
        /// buffer and vertex attribute buffer textures (vertex) or the topology remap texture and geometry output buffers
        /// (geometry), and the private variables.
        /// </summary>
        private ResourceManager CreateResourceManager(bool vertexAsCompute)
        {
            ResourceManager resourceManager = new(Definitions.Stage, GpuAccessor, GetResourceReservations());
            ResourceReservations reservations = resourceManager.Reservations;

            if (IsTransformFeedbackEmulated)
            {
                StructureType tfeDataStruct = WordArrayStruct(AggregateType.U32);

                for (int i = 0; i < ResourceReservations.TfeBuffersCount; i++)
                {
                    int binding = reservations.GetTfeBufferStorageBufferBinding(i);
                    resourceManager.Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, 1, binding, $"tfe_data{i}", tfeDataStruct));
                }
            }

            if (vertexAsCompute)
            {
                int vertexInfoCbBinding = reservations.VertexInfoConstantBufferBinding;
                resourceManager.Properties.AddOrUpdateConstantBuffer(new(BufferLayout.Std140, 0, vertexInfoCbBinding, "vb_info", VertexInfoBuffer.GetStructureType()));

                StructureType vertexOutputStruct = WordArrayStruct(AggregateType.FP32);

                int vertexOutputSbBinding = reservations.VertexOutputStorageBufferBinding;
                resourceManager.Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, 1, vertexOutputSbBinding, "vertex_output", vertexOutputStruct));

                if (Stage == ShaderStage.Vertex)
                {
                    SetBindingPair ibSetAndBinding = reservations.GetIndexBufferTextureSetAndBinding();
                    resourceManager.Properties.AddOrUpdateTexture(new(ibSetAndBinding.SetIndex, ibSetAndBinding.Binding, "ib_data", SamplerType.TextureBuffer));

                    for (int inputMap = _program.AttributeUsage.UsedInputAttributes; inputMap != 0; )
                    {
                        int location = BitOperations.TrailingZeroCount(inputMap);
                        SetBindingPair setAndBinding = reservations.GetVertexBufferTextureSetAndBinding(location);
                        resourceManager.Properties.AddOrUpdateTexture(new(setAndBinding.SetIndex, setAndBinding.Binding, $"vb_data{location}", SamplerType.TextureBuffer));

                        inputMap &= ~(1 << location);
                    }
                }
                else if (Stage == ShaderStage.Geometry)
                {
                    SetBindingPair trbSetAndBinding = reservations.GetTopologyRemapBufferTextureSetAndBinding();
                    resourceManager.Properties.AddOrUpdateTexture(new(trbSetAndBinding.SetIndex, trbSetAndBinding.Binding, "trb_data", SamplerType.TextureBuffer));

                    int geometryVbOutputSbBinding = reservations.GeometryVertexOutputStorageBufferBinding;
                    resourceManager.Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, 1, geometryVbOutputSbBinding, "geometry_vb_output", vertexOutputStruct));

                    int geometryIbOutputSbBinding = reservations.GeometryIndexOutputStorageBufferBinding;
                    resourceManager.Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, 1, geometryIbOutputSbBinding, "geometry_ib_output", WordArrayStruct(AggregateType.U32)));
                }

                resourceManager.SetVertexAsComputeLocalMemories(Definitions.Stage, Definitions.InputTopology);
            }

            return resourceManager;
        }

        /// <summary>A buffer of one runtime array of 32-bit words, "data".</summary>
        private static StructureType WordArrayStruct(AggregateType elementType)
        {
            return new StructureType(new StructureField[] { new(AggregateType.Array | elementType, "data", 0) });
        }

        /// <summary>
        /// The bindings this program reserves and, always computed as for vertex/geometry as compute, its output layout
        /// (a passthrough geometry shader's outputs include what the vertex stage writes).
        /// </summary>
        public ResourceReservations GetResourceReservations()
        {
            IoUsage ioUsage = _program.GetIoUsage();

            if (Definitions.GpPassthrough)
            {
                ioUsage = ioUsage.Combine(_vertexOutput);
            }

            return new ResourceReservations(GpuAccessor, IsTransformFeedbackEmulated, vertexAsCompute: true, _vertexOutput, ioUsage);
        }
    }
}
