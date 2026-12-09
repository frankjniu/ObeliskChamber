// Our SPIR-V back end: the shader's interface (inputs, outputs, built-ins, the gl_PerVertex blocks) and the IR-to-SPIR-V built-in
// map. Output order and ids match Ryujinx's CodeGen/Spirv Declarations and IoMap (MIT), which this replaced; see Emitter.cs.
// Our additions there are kept: SampleId (PIXLD) with SampleRateShading, and gl_ClipDistance as 7 floats in gl_PerVertex.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using Nx.Shaders.Spirv;
using System;
using System.Collections.Generic;
using static Spv.Specification;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    static class Interface
    {
        // At least 16 attributes are guaranteed by the Vulkan specification.
        private const int MaxAttributes = 16;

        public static (BuiltIn BuiltIn, AggregateType Type) BuiltInOf(IoVariable v) => v switch
        {
            IoVariable.BaseInstance => (BuiltIn.BaseInstance, AggregateType.S32),
            IoVariable.BaseVertex => (BuiltIn.BaseVertex, AggregateType.S32),
            IoVariable.ClipDistance => (BuiltIn.ClipDistance, AggregateType.Array | AggregateType.FP32),
            IoVariable.CtaId => (BuiltIn.WorkgroupId, AggregateType.Vector3 | AggregateType.U32),
            IoVariable.DrawIndex => (BuiltIn.DrawIndex, AggregateType.S32),
            IoVariable.FragmentCoord => (BuiltIn.FragCoord, AggregateType.Vector4 | AggregateType.FP32),
            IoVariable.FragmentOutputDepth => (BuiltIn.FragDepth, AggregateType.FP32),
            IoVariable.FrontFacing => (BuiltIn.FrontFacing, AggregateType.Bool),
            IoVariable.GlobalId => (BuiltIn.GlobalInvocationId, AggregateType.Vector3 | AggregateType.U32),
            IoVariable.InstanceId => (BuiltIn.InstanceId, AggregateType.S32),
            IoVariable.InstanceIndex => (BuiltIn.InstanceIndex, AggregateType.S32),
            IoVariable.InvocationId => (BuiltIn.InvocationId, AggregateType.S32),
            IoVariable.Layer => (BuiltIn.Layer, AggregateType.S32),
            IoVariable.PatchVertices => (BuiltIn.PatchVertices, AggregateType.S32),
            IoVariable.PointCoord => (BuiltIn.PointCoord, AggregateType.Vector2 | AggregateType.FP32),
            IoVariable.PointSize => (BuiltIn.PointSize, AggregateType.FP32),
            IoVariable.Position => (BuiltIn.Position, AggregateType.Vector4 | AggregateType.FP32),
            IoVariable.PrimitiveId => (BuiltIn.PrimitiveId, AggregateType.S32),
            IoVariable.SampleId => (BuiltIn.SampleId, AggregateType.S32),
            IoVariable.SubgroupEqMask => (BuiltIn.SubgroupEqMask, AggregateType.Vector4 | AggregateType.U32),
            IoVariable.SubgroupGeMask => (BuiltIn.SubgroupGeMask, AggregateType.Vector4 | AggregateType.U32),
            IoVariable.SubgroupGtMask => (BuiltIn.SubgroupGtMask, AggregateType.Vector4 | AggregateType.U32),
            IoVariable.SubgroupSize => (BuiltIn.SubgroupSize, AggregateType.U32),
            IoVariable.SubgroupLaneId => (BuiltIn.SubgroupLocalInvocationId, AggregateType.U32),
            IoVariable.SubgroupLeMask => (BuiltIn.SubgroupLeMask, AggregateType.Vector4 | AggregateType.U32),
            IoVariable.SubgroupLtMask => (BuiltIn.SubgroupLtMask, AggregateType.Vector4 | AggregateType.U32),
            IoVariable.TessellationCoord => (BuiltIn.TessCoord, AggregateType.Vector3 | AggregateType.FP32),
            IoVariable.TessellationLevelInner => (BuiltIn.TessLevelInner, AggregateType.Array | AggregateType.FP32),
            IoVariable.TessellationLevelOuter => (BuiltIn.TessLevelOuter, AggregateType.Array | AggregateType.FP32),
            IoVariable.ThreadId => (BuiltIn.LocalInvocationId, AggregateType.Vector3 | AggregateType.U32),
            IoVariable.ThreadKill => (BuiltIn.HelperInvocation, AggregateType.Bool),
            IoVariable.VertexId => (BuiltIn.VertexId, AggregateType.S32),
            IoVariable.VertexIndex => (BuiltIn.VertexIndex, AggregateType.S32),
            IoVariable.ViewportIndex => (BuiltIn.ViewportIndex, AggregateType.S32),
            IoVariable.ViewportMask => (BuiltIn.ViewportMaskNV, AggregateType.Array | AggregateType.S32),
            _ => (default, AggregateType.Invalid),
        };

        private static int ArrayLengthOf(IoVariable v) => v switch
        {
            IoVariable.ClipDistance => 8,
            IoVariable.TessellationLevelInner => 2,
            IoVariable.TessellationLevelOuter => 4,
            IoVariable.ViewportMask => 1,
            IoVariable.UserDefined => MaxAttributes,
            _ => 1,
        };

        /// <summary>Inputs of tessellation and geometry stages that are arrays with one element per input vertex.</summary>
        private static bool IsPerVertex(IoVariable v, ShaderStage stage, bool isOutput)
        {
            bool perVertexKind = v is IoVariable.Layer or IoVariable.ViewportIndex or IoVariable.PointSize or IoVariable.Position or
                IoVariable.UserDefined or IoVariable.ClipDistance or IoVariable.PointCoord or IoVariable.ViewportMask;

            return perVertexKind && !isOutput &&
                   stage is ShaderStage.TessellationControl or ShaderStage.TessellationEvaluation or ShaderStage.Geometry;
        }

        /// <summary>Built-ins that live in the gl_PerVertex block rather than in variables of their own.</summary>
        public static bool InPerVertexBlock(IoVariable v) => v is IoVariable.Position or IoVariable.PointSize or IoVariable.ClipDistance;

        /// <summary>Whether the gl_PerVertex variable for this storage is an array indexed by vertex first.</summary>
        public static bool PerVertexBlockIsArray(StorageKind kind, ShaderStage stage) => kind == StorageKind.Output
            ? stage == ShaderStage.TessellationControl
            : stage is ShaderStage.TessellationControl or ShaderStage.TessellationEvaluation or ShaderStage.Geometry;

        public static int PerVertexField(IoVariable v) => v switch
        {
            IoVariable.Position => 0,
            IoVariable.PointSize => 1,
            IoVariable.ClipDistance => 2,
            _ => throw new ArgumentException($"Invalid built-in variable {v}."),
        };

        public static Dictionary<IoDefinition, SpvId> VariablesOf(Emitter e, bool isOutput, bool isPerPatch) => isPerPatch
            ? (isOutput ? e.OutputsPerPatch : e.InputsPerPatch)
            : (isOutput ? e.Outputs : e.Inputs);

        public static void DeclareAll(Emitter e)
        {
            ShaderDefinitions defs = e.Definitions;

            // Dual-source blending: the two lowest colour outputs become location N index 0 and 1.
            int firstColor = int.MaxValue;

            if (defs.Stage == ShaderStage.Fragment && defs.DualSourceBlend)
            {
                foreach (IoDefinition io in e.Info.IoDefinitions)
                {
                    if (io.IoVariable == IoVariable.FragmentOutputColor && io.Location < firstColor)
                    {
                        firstColor = io.Location;
                    }
                }
            }

            foreach (IoDefinition io in e.Info.IoDefinitions)
            {
                PixelImap interpolation = PixelImap.Unused;

                if (defs.Stage == ShaderStage.Fragment)
                {
                    if (io.IoVariable == IoVariable.UserDefined)
                    {
                        interpolation = defs.ImapTypes[io.Location].GetFirstUsedType();
                    }
                    else if ((BuiltInOf(io.IoVariable).Type & AggregateType.ElementTypeMask) is AggregateType.S32 or AggregateType.U32)
                    {
                        interpolation = PixelImap.Constant;
                    }
                }
                else if (InPerVertexBlock(io.IoVariable))
                {
                    continue;
                }

                Declare(e, io, io.StorageKind.IsOutput(), io.StorageKind.IsPerPatch(), interpolation, firstColor);
            }

            DeclarePerVertexBlocks(e);
        }

        private static SpvId PerVertexStruct(Emitter e)
        {
            SpvId vec4 = e.TypeVector(e.F32(), 4);
            SpvId f32 = e.F32();
            SpvId clip = e.TypeArray(e.F32(), e.Constant(e.U32(), 7));
            SpvId cull = e.TypeArray(e.F32(), e.Constant(e.U32(), 1));

            SpvId type = e.TypeStruct(true, vec4, f32, clip, cull);

            e.Name(type, "gl_PerVertex");
            e.MemberName(type, 0, "gl_Position");
            e.MemberName(type, 1, "gl_PointSize");
            e.MemberName(type, 2, "gl_ClipDistance");
            e.MemberName(type, 3, "gl_CullDistance");
            e.Decorate(type, Decoration.Block);

            if (e.Host.ReducedPrecision)
            {
                e.MemberDecorate(type, 0, Decoration.Invariant);
            }

            e.MemberDecorate(type, 0, Decoration.BuiltIn, (LiteralInteger)BuiltIn.Position);
            e.MemberDecorate(type, 1, Decoration.BuiltIn, (LiteralInteger)BuiltIn.PointSize);
            e.MemberDecorate(type, 2, Decoration.BuiltIn, (LiteralInteger)BuiltIn.ClipDistance);
            e.MemberDecorate(type, 3, Decoration.BuiltIn, (LiteralInteger)BuiltIn.CullDistance);

            return type;
        }

        /// <summary>gl_in (stages after the vertex stage) and the output gl_PerVertex, for the vertex/tessellation/geometry stages.</summary>
        private static void DeclarePerVertexBlocks(Emitter e)
        {
            ShaderDefinitions defs = e.Definitions;

            if (!defs.Stage.IsVtg)
            {
                return;
            }

            if (defs.Stage != ShaderStage.Vertex)
            {
                SpvId inStruct = PerVertexStruct(e);
                int vertices = defs.Stage == ShaderStage.Geometry ? defs.InputTopology.InputVertexCount : 32;
                SpvId inArray = e.TypeArray(inStruct, e.Constant(e.U32(), vertices));
                SpvId inVariable = e.Variable(e.TypePointer(StorageClass.Input, inArray), StorageClass.Input);

                e.Name(inVariable, "gl_in");
                e.AddGlobalVariable(inVariable);
                e.Inputs.Add(new IoDefinition(StorageKind.Input, IoVariable.Position), inVariable);

                if (defs.Stage == ShaderStage.Geometry && defs.GpPassthrough && e.Host.SupportsGeometryShaderPassthrough)
                {
                    for (int field = 0; field < 4; field++)
                    {
                        e.MemberDecorate(inStruct, field, Decoration.PassthroughNV);
                    }
                }
            }

            SpvId outStruct = PerVertexStruct(e);

            void TransformFeedback(IoVariable v, int field)
            {
                if (defs.TryGetTransformFeedbackOutput(v, 0, 0, out TransformFeedbackOutput xfb))
                {
                    e.MemberDecorate(outStruct, field, Decoration.XfbBuffer, (LiteralInteger)xfb.Buffer);
                    e.MemberDecorate(outStruct, field, Decoration.XfbStride, (LiteralInteger)xfb.Stride);
                    e.MemberDecorate(outStruct, field, Decoration.Offset, (LiteralInteger)xfb.Offset);
                }
            }

            TransformFeedback(IoVariable.Position, 0);
            TransformFeedback(IoVariable.PointSize, 1);
            TransformFeedback(IoVariable.ClipDistance, 2);

            SpvId outType = defs.Stage == ShaderStage.TessellationControl
                ? e.TypeArray(outStruct, e.Constant(e.U32(), defs.ThreadsPerInputPrimitive))
                : outStruct;

            SpvId outVariable = e.Variable(e.TypePointer(StorageClass.Output, outType), StorageClass.Output);

            e.AddGlobalVariable(outVariable);
            e.Outputs.Add(new IoDefinition(StorageKind.Output, IoVariable.Position), outVariable);
        }

        private static void Declare(Emitter e, IoDefinition io, bool isOutput, bool isPerPatch, PixelImap interpolation, int firstColor)
        {
            ShaderDefinitions defs = e.Definitions;
            IoVariable v = io.IoVariable;
            StorageClass storageClass = isOutput ? StorageClass.Output : StorageClass.Input;

            bool isBuiltIn = false;
            BuiltIn builtIn = default;
            AggregateType type;

            if (v == IoVariable.UserDefined)
            {
                type = defs.GetUserDefinedType(io.Location, isOutput);
            }
            else if (v == IoVariable.FragmentOutputColor)
            {
                type = defs.GetFragmentOutputColorType(io.Location);
            }
            else
            {
                (builtIn, type) = BuiltInOf(v);
                isBuiltIn = true;

                if (v == IoVariable.SampleId)
                {
                    e.AddCapability(Capability.SampleRateShading);
                }

                if (type == AggregateType.Invalid)
                {
                    throw new InvalidOperationException($"Unknown variable {v}.");
                }
            }

            // One component of a location, or as many components as transform feedback captures from it.
            bool hasComponent = defs.HasPerLocationInputOrOutputComponent(v, io.Location, io.Component, isOutput);

            if (hasComponent)
            {
                type &= AggregateType.ElementTypeMask;
            }
            else if (v == IoVariable.UserDefined && defs.HasTransformFeedbackOutputs(isOutput))
            {
                type &= AggregateType.ElementTypeMask;
                type |= defs.GetTransformFeedbackOutputComponents(io.Location, io.Component) switch
                {
                    2 => AggregateType.Vector2,
                    3 => AggregateType.Vector3,
                    4 => AggregateType.Vector4,
                    _ => AggregateType.Invalid,
                };
            }

            SpvId spvType = e.TypeOf(type, ArrayLengthOf(v));
            bool passthrough = false;

            if (!isPerPatch && IsPerVertex(v, defs.Stage, isOutput))
            {
                int vertices = defs.Stage == ShaderStage.Geometry ? defs.InputTopology.InputVertexCount : 32;
                spvType = e.TypeArray(spvType, e.Constant(e.U32(), vertices));
                passthrough = defs.GpPassthrough && e.Host.SupportsGeometryShaderPassthrough;
            }

            if (defs.Stage == ShaderStage.TessellationControl && isOutput && !isPerPatch)
            {
                spvType = e.TypeArray(spvType, e.Constant(e.U32(), defs.ThreadsPerInputPrimitive));
            }

            SpvId variable = e.Variable(e.TypePointer(storageClass, spvType), storageClass);

            if (passthrough)
            {
                e.Decorate(variable, Decoration.PassthroughNV);
            }

            if (isBuiltIn)
            {
                if (isPerPatch)
                {
                    e.Decorate(variable, Decoration.Patch);
                }

                if (e.Host.ReducedPrecision && v == IoVariable.Position)
                {
                    e.Decorate(variable, Decoration.Invariant);
                }

                e.Decorate(variable, Decoration.BuiltIn, (LiteralInteger)builtIn);
            }
            else if (isPerPatch)
            {
                e.Decorate(variable, Decoration.Patch);

                if (v == IoVariable.UserDefined)
                {
                    e.Decorate(variable, Decoration.Location, (LiteralInteger)e.AttributeUsage.GetPerPatchAttributeLocation(io.Location));
                }
            }
            else if (v == IoVariable.UserDefined)
            {
                e.Decorate(variable, Decoration.Location, (LiteralInteger)io.Location);

                if (hasComponent)
                {
                    e.Decorate(variable, Decoration.Component, (LiteralInteger)io.Component);
                }

                if (!isOutput &&
                    (e.AttributeUsage.PassthroughAttributes & (1 << io.Location)) != 0 &&
                    e.Host.SupportsGeometryShaderPassthrough)
                {
                    e.Decorate(variable, Decoration.PassthroughNV);
                }
            }
            else if (v == IoVariable.FragmentOutputColor)
            {
                int index = io.Location - firstColor;

                if (defs.Stage == ShaderStage.Fragment && defs.DualSourceBlend && (uint)index < 2)
                {
                    e.Decorate(variable, Decoration.Location, (LiteralInteger)firstColor);
                    e.Decorate(variable, Decoration.Index, (LiteralInteger)index);
                }
                else
                {
                    e.Decorate(variable, Decoration.Location, (LiteralInteger)io.Location);
                }
            }

            if (!isOutput)
            {
                if (interpolation == PixelImap.Constant)
                {
                    e.Decorate(variable, Decoration.Flat);
                }
                else if (interpolation == PixelImap.ScreenLinear)
                {
                    e.Decorate(variable, Decoration.NoPerspective);
                }
            }
            else if (defs.TryGetTransformFeedbackOutput(v, io.Location, io.Component, out TransformFeedbackOutput xfb))
            {
                e.Decorate(variable, Decoration.XfbBuffer, (LiteralInteger)xfb.Buffer);
                e.Decorate(variable, Decoration.XfbStride, (LiteralInteger)xfb.Stride);
                e.Decorate(variable, Decoration.Offset, (LiteralInteger)xfb.Offset);
            }

            e.AddGlobalVariable(variable);
            VariablesOf(e, isOutput, isPerPatch).Add(io, variable);
        }
    }
}
