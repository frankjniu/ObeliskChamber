// What the translator knows about a program besides its code: the stage, compute work-group size, the graphics state at
// translation time (tessellation layout, alpha test, viewport and depth modes, attribute and render target types), the
// header's geometry and fragment fields, whether inputs or outputs are indexed (then declared as arrays), and the
// transform feedback layout: which output word goes to which buffer, offset and stride.
//
// Derived from Ryujinx's Translation/ShaderDefinitions (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results. Kept as it was: the transform feedback map is filled in the constructor, so the per-component check it makes
// sees LastInVertexPipeline as the constructor left it (false in the vertex-only constructor, which callers set later).

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using System.Numerics;

namespace Ryujinx.Graphics.Shader.Translation
{
    class ShaderDefinitions
    {
        private readonly GpuGraphicsState _graphicsState;

        public ShaderStage Stage { get; }

        public int ComputeLocalSizeX { get; }
        public int ComputeLocalSizeY { get; }
        public int ComputeLocalSizeZ { get; }

        public bool TessCw => _graphicsState.TessCw;
        public TessPatchType TessPatchType => _graphicsState.TessPatchType;
        public TessSpacing TessSpacing => _graphicsState.TessSpacing;

        public bool AlphaToCoverageDitherEnable => _graphicsState.AlphaToCoverageEnable && _graphicsState.AlphaToCoverageDitherEnable;
        public bool ViewportTransformDisable => _graphicsState.ViewportTransformDisable;
        public bool DepthMode => _graphicsState.DepthMode;
        public float PointSize => _graphicsState.PointSize;
        public AlphaTestOp AlphaTestCompare => _graphicsState.AlphaTestCompare;
        public float AlphaTestReference => _graphicsState.AlphaTestReference;

        public bool GpPassthrough { get; }
        public bool LastInVertexPipeline { get; set; }

        public int ThreadsPerInputPrimitive { get; private set; }

        public InputTopology InputTopology => _graphicsState.Topology;
        public OutputTopology OutputTopology { get; }
        public int MaxOutputVertices { get; }

        public bool DualSourceBlend => _graphicsState.DualSourceBlendEnable;
        public bool EarlyZForce => _graphicsState.EarlyZForce;
        public bool YNegateEnabled => _graphicsState.YNegateEnabled;
        public bool OriginUpperLeft => _graphicsState.OriginUpperLeft;
        public bool HalvePrimitiveId => _graphicsState.HalvePrimitiveId;

        public ImapPixelType[] ImapTypes { get; }
        public bool IaIndexing { get; private set; }
        public bool OaIndexing { get; private set; }

        public int OmapTargets { get; }
        public bool OmapSampleMask { get; }
        public bool OmapDepth { get; }

        public bool SupportsScaledVertexFormats { get; }

        public bool TransformFeedbackEnabled { get; }

        /// <summary>Per output word (0xc0 words: attribute byte address / 4), where it is captured; null without transform feedback.</summary>
        private readonly TransformFeedbackOutput[] _transformFeedbackOutputs;

        /// <summary>Captured outputs by I/O variable, location and component (component 0 unless the location is captured per component).</summary>
        private readonly Dictionary<CapturedOutput, TransformFeedbackOutput> _capturedOutputs;

        private readonly record struct CapturedOutput(IoVariable IoVariable, int Location, int Component);

        /// <summary>A vertex stage with only transform feedback state (the vertex passthrough of vertex/geometry as compute).</summary>
        public ShaderDefinitions(ShaderStage stage, ulong transformFeedbackVecMap, TransformFeedbackOutput[] transformFeedbackOutputs)
        {
            Stage = stage;
            TransformFeedbackEnabled = transformFeedbackOutputs != null;
            _transformFeedbackOutputs = transformFeedbackOutputs;
            _capturedOutputs = new();

            MapCapturedOutputs(transformFeedbackVecMap, transformFeedbackOutputs);
        }

        public ShaderDefinitions(ShaderStage stage, int computeLocalSizeX, int computeLocalSizeY, int computeLocalSizeZ)
        {
            Stage = stage;
            ComputeLocalSizeX = computeLocalSizeX;
            ComputeLocalSizeY = computeLocalSizeY;
            ComputeLocalSizeZ = computeLocalSizeZ;
        }

        /// <summary>A graphics stage without header I/O maps (the generated geometry passthrough).</summary>
        public ShaderDefinitions(
            ShaderStage stage,
            GpuGraphicsState graphicsState,
            bool gpPassthrough,
            int threadsPerInputPrimitive,
            OutputTopology outputTopology,
            int maxOutputVertices)
        {
            Stage = stage;
            _graphicsState = graphicsState;
            GpPassthrough = gpPassthrough;
            ThreadsPerInputPrimitive = threadsPerInputPrimitive;
            OutputTopology = outputTopology;
            MaxOutputVertices = maxOutputVertices;
        }

        public ShaderDefinitions(
            ShaderStage stage,
            GpuGraphicsState graphicsState,
            bool gpPassthrough,
            int threadsPerInputPrimitive,
            OutputTopology outputTopology,
            int maxOutputVertices,
            ImapPixelType[] imapTypes,
            int omapTargets,
            bool omapSampleMask,
            bool omapDepth,
            bool supportsScaledVertexFormats,
            ulong transformFeedbackVecMap,
            TransformFeedbackOutput[] transformFeedbackOutputs)
        {
            Stage = stage;
            _graphicsState = graphicsState;
            GpPassthrough = gpPassthrough;
            ThreadsPerInputPrimitive = threadsPerInputPrimitive;
            OutputTopology = outputTopology;
            // A passthrough geometry shader emits each input vertex once.
            MaxOutputVertices = gpPassthrough ? graphicsState.Topology.InputVertexCountNoAdjacency : maxOutputVertices;
            ImapTypes = imapTypes;
            OmapTargets = omapTargets;
            OmapSampleMask = omapSampleMask;
            OmapDepth = omapDepth;
            LastInVertexPipeline = stage < ShaderStage.Fragment;
            SupportsScaledVertexFormats = supportsScaledVertexFormats;
            TransformFeedbackEnabled = transformFeedbackOutputs != null;
            _transformFeedbackOutputs = transformFeedbackOutputs;
            _capturedOutputs = new();

            MapCapturedOutputs(transformFeedbackVecMap, transformFeedbackOutputs);
        }

        /// <summary>
        /// Maps each captured output word (vecMap: one bit per 4-word attribute) to its I/O variable. A user attribute
        /// location whose captured components are not consecutive in the buffer is mapped per component; the first word
        /// mapped for a key wins.
        /// </summary>
        private void MapCapturedOutputs(ulong vecMap, TransformFeedbackOutput[] outputs)
        {
            while (vecMap != 0)
            {
                int vecIndex = BitOperations.TrailingZeroCount(vecMap);

                for (int subIndex = 0; subIndex < 4; subIndex++)
                {
                    int wordOffset = vecIndex * 4 + subIndex;

                    if (!outputs[wordOffset].Valid)
                    {
                        continue;
                    }

                    IoVariable ioVariable = Instructions.AttributeMap.GetIoVariable(this, wordOffset * 4, out int location);
                    int component = HasPerLocationInputOrOutputComponent(ioVariable, location, subIndex, isOutput: true) ? subIndex : 0;

                    _capturedOutputs.TryAdd(new CapturedOutput(ioVariable, location, component), outputs[wordOffset]);
                }

                vecMap &= ~(1UL << vecIndex);
            }
        }

        public void EnableInputIndexing()
        {
            IaIndexing = true;
        }

        public void EnableOutputIndexing()
        {
            OaIndexing = true;
        }

        public bool TryGetTransformFeedbackOutput(IoVariable ioVariable, int location, int component, out TransformFeedbackOutput transformFeedbackOutput)
        {
            if (!TransformFeedbackEnabled || !(LastInVertexPipeline || Stage == ShaderStage.Fragment))
            {
                transformFeedbackOutput = default;
                return false;
            }

            return _capturedOutputs.TryGetValue(new CapturedOutput(ioVariable, location, component), out transformFeedbackOutput);
        }

        /// <summary>Outputs are captured from the last vertex-pipeline stage; the fragment stage matches its inputs to them.</summary>
        public bool HasTransformFeedbackOutputs(bool isOutput)
        {
            return TransformFeedbackEnabled && ((isOutput && LastInVertexPipeline) || (!isOutput && Stage == ShaderStage.Fragment));
        }

        /// <summary>Whether the variable is declared once per location (user attributes when not indexed, fragment colors).</summary>
        public bool HasPerLocationInputOrOutput(IoVariable ioVariable, bool isOutput)
        {
            if (ioVariable == IoVariable.UserDefined)
            {
                return isOutput ? !OaIndexing : !IaIndexing;
            }

            return ioVariable == IoVariable.FragmentOutputColor;
        }

        /// <summary>Whether a user attribute is declared per component: captured, and its component not in a consecutive run from x.</summary>
        public bool HasPerLocationInputOrOutputComponent(IoVariable ioVariable, int location, int component, bool isOutput)
        {
            if (ioVariable != IoVariable.UserDefined || !HasTransformFeedbackOutputs(isOutput))
            {
                return false;
            }

            return GetTransformFeedbackOutputComponents(location, component) == 1;
        }

        public TransformFeedbackOutput GetTransformFeedbackOutput(int wordOffset)
        {
            return _transformFeedbackOutputs[wordOffset];
        }

        public TransformFeedbackOutput GetTransformFeedbackOutput(int location, int component)
        {
            return GetTransformFeedbackOutput(UserWord(location) + component);
        }

        /// <summary>
        /// The number of components, from x, of the location that are captured at consecutive buffer offsets (1 to 4), or 1
        /// if the component asked for is past that run.
        /// </summary>
        public int GetTransformFeedbackOutputComponents(int location, int component)
        {
            int baseIndex = UserWord(location);
            int count = 1;

            while (count < 4)
            {
                TransformFeedbackOutput prev = _transformFeedbackOutputs[baseIndex + count - 1];
                TransformFeedbackOutput curr = _transformFeedbackOutputs[baseIndex + count];

                if (!prev.Valid || !curr.Valid || prev.Offset + 4 != curr.Offset)
                {
                    break;
                }

                count++;
            }

            return component >= count ? 1 : count;
        }

        private static int UserWord(int location) => AttributeConsts.UserAttributeBase / 4 + location * 4;

        public AggregateType GetFragmentOutputColorType(int location)
        {
            return AggregateType.Vector4 | _graphicsState.FragmentOutputTypes[location].Aggregate;
        }

        public AggregateType GetUserDefinedType(int location, bool isOutput)
        {
            if (isOutput ? OaIndexing : IaIndexing)
            {
                return AggregateType.Array | AggregateType.Vector4 | AggregateType.FP32;
            }

            // Vertex inputs take the vertex attribute format's type; everything else is float.
            AggregateType elementType = Stage == ShaderStage.Vertex && !isOutput
                ? _graphicsState.AttributeTypes[location].AsAggregate(SupportsScaledVertexFormats)
                : AggregateType.FP32;

            return AggregateType.Vector4 | elementType;
        }

        public AttributeType GetAttributeType(int location)
        {
            return _graphicsState.AttributeTypes[location];
        }

        public bool IsAttributeSint(int location)
        {
            return (_graphicsState.AttributeTypes[location] & ~AttributeType.AnyPacked) == AttributeType.Sint;
        }

        public bool IsAttributePacked(int location)
        {
            return _graphicsState.AttributeTypes[location].HasFlag(AttributeType.Packed);
        }

        public bool IsAttributePackedRgb10A2Signed(int location)
        {
            return _graphicsState.AttributeTypes[location].HasFlag(AttributeType.PackedRgb10A2Signed);
        }

        /// <summary>Index buffer words one geometry invocation may write: its vertices plus one restart index per strip.</summary>
        public int GetGeometryOutputIndexBufferStridePerInstance()
        {
            return MaxOutputVertices + OutputTopology switch
            {
                OutputTopology.LineStrip => MaxOutputVertices / 2,
                OutputTopology.TriangleStrip => MaxOutputVertices / 3,
                _ => MaxOutputVertices,
            };
        }

        public int GetGeometryOutputIndexBufferStride()
        {
            return GetGeometryOutputIndexBufferStridePerInstance() * ThreadsPerInputPrimitive;
        }
    }
}
