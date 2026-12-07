// Our SPIR-V back end: structured IR (Ryujinx's StructuredProgramInfo) to a SPIR-V 1.3 module, written with our writer (../spirv).
// This file: capabilities, functions, entry point and execution modes, and the walk over each function's structured blocks.
//
// Replaced Ryujinx's CodeGen/Spirv (MIT, Copyright (c) Ryujinx Team and Contributors) with output byte-identical to it, including
// our former spirv-else-if change (from SuperMarioWonderRecomp tools/maxwell, MIT, BelmanteGu). See Emitter.cs for the id-order rule.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.CodeGen;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using Nx.Shaders.Spirv;
using System;
using System.Collections.Generic;
using static Spv.Specification;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    static class SpirvBackend
    {
        public static byte[] Generate(StructuredProgramInfo info, CodeGenParameters parameters)
        {
            Emitter e = new(info, parameters);
            ShaderDefinitions defs = parameters.Definitions;

            DeclareCapabilities(e, defs);

            // SwizzleAdd (FSWZADD) picks its factors by lane, so it needs the lane id and subgroup size inputs.
            if ((info.HelperFunctionsMask & HelperFunctionsMask.SwizzleAdd) != 0)
            {
                info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.SubgroupLaneId));
                info.IoDefinitions.Add(new IoDefinition(StorageKind.Input, IoVariable.SubgroupSize));
            }

            Resources.DeclareAll(e);

            // Declare every function before writing any body, so calls can name functions defined later.
            foreach (StructuredFunction function in info.Functions)
            {
                SpvId returnType = e.TypeOf(function.ReturnType);
                SpvId[] parameterTypes = new SpvId[function.InArguments.Length + function.OutArguments.Length];

                for (int i = 0; i < parameterTypes.Length; i++)
                {
                    parameterTypes[i] = e.TypePointer(StorageClass.Function, e.TypeOf(function.GetArgumentType(i)));
                }

                SpvId functionType = e.TypeFunction(returnType, false, parameterTypes);
                e.AddFunctionDeclaration(function, e.Function(returnType, FunctionControlMask.MaskNone, functionType));
            }

            for (int i = 0; i < info.Functions.Count; i++)
            {
                WriteFunction(e, i);
            }

            return e.Generate();
        }

        private static bool Has(Emitter e, StorageKind kind, IoVariable v) => e.Info.IoDefinitions.Contains(new IoDefinition(kind, v));

        private static void DeclareCapabilities(Emitter e, ShaderDefinitions defs)
        {
            e.AddCapability(Capability.Shader);
            e.SetMemoryModel(AddressingModel.Logical, MemoryModel.GLSL450);

            e.AddCapability(Capability.GroupNonUniformBallot);
            e.AddCapability(Capability.GroupNonUniformShuffle);
            e.AddCapability(Capability.GroupNonUniformVote);
            e.AddCapability(Capability.ImageBuffer);
            e.AddCapability(Capability.ImageGatherExtended);
            e.AddCapability(Capability.ImageQuery);
            e.AddCapability(Capability.SampledBuffer);

            if (e.Host.SupportsShaderFloat64)
            {
                e.AddCapability(Capability.Float64);
            }

            if (defs.TransformFeedbackEnabled && defs.LastInVertexPipeline)
            {
                e.AddCapability(Capability.TransformFeedback);
            }

            switch (defs.Stage)
            {
                case ShaderStage.Fragment:
                    if (Has(e, StorageKind.Input, IoVariable.Layer) || Has(e, StorageKind.Input, IoVariable.PrimitiveId))
                    {
                        e.AddCapability(Capability.Geometry);
                    }

                    if (e.Host.SupportsFragmentShaderInterlock)
                    {
                        e.AddCapability(Capability.FragmentShaderPixelInterlockEXT);
                        e.AddExtension("SPV_EXT_fragment_shader_interlock");
                    }

                    break;

                case ShaderStage.Geometry:
                    e.AddCapability(Capability.Geometry);

                    if (defs.GpPassthrough && e.Host.SupportsGeometryShaderPassthrough)
                    {
                        e.AddExtension("SPV_NV_geometry_shader_passthrough");
                        e.AddCapability(Capability.GeometryShaderPassthroughNV);
                    }

                    break;

                case ShaderStage.TessellationControl:
                case ShaderStage.TessellationEvaluation:
                    e.AddCapability(Capability.Tessellation);
                    break;

                case ShaderStage.Vertex:
                    e.AddCapability(Capability.DrawParameters);
                    break;
            }

            if (defs.Stage is not (ShaderStage.Fragment or ShaderStage.Geometry or ShaderStage.Compute) &&
                (Has(e, StorageKind.Output, IoVariable.Layer) || Has(e, StorageKind.Output, IoVariable.ViewportIndex)))
            {
                e.AddExtension("SPV_EXT_shader_viewport_index_layer");
                e.AddCapability(Capability.ShaderViewportIndexLayerEXT);
            }

            if (Has(e, StorageKind.Output, IoVariable.ViewportMask))
            {
                e.AddExtension("SPV_NV_viewport_array2");
                e.AddCapability(Capability.ShaderViewportMaskNV);
            }
        }

        private static void WriteFunction(Emitter e, int index)
        {
            (StructuredFunction function, SpvId id) = e.GetFunction(index);

            e.AddFunction(id);
            e.BeginFunction(index);

            Resources.DeclareParameters(e, function);
            e.Enter(function.MainBlock);
            Resources.DeclareLocals(e, function);

            WriteBlock(e, function.MainBlock);

            // A function must end in a return (or kill).
            if (function.MainBlock.Last is not AstOperation { Inst: IrOp.Return or IrOp.Discard })
            {
                e.Return();
            }

            e.FunctionEnd();

            if (index == 0)
            {
                DeclareEntryPoint(e, id);
            }
        }

        private static void DeclareEntryPoint(Emitter e, SpvId main)
        {
            ShaderDefinitions defs = e.Definitions;

            e.AddEntryPoint(ExecutionModelOf(defs.Stage), main, "main", e.EntryPointInterface());

            switch (defs.Stage)
            {
                case ShaderStage.TessellationControl:
                    e.AddExecutionMode(main, ExecutionMode.OutputVertices, (LiteralInteger)defs.ThreadsPerInputPrimitive);
                    break;

                case ShaderStage.TessellationEvaluation:
                    switch (defs.TessPatchType)
                    {
                        case TessPatchType.Isolines: e.AddExecutionMode(main, ExecutionMode.Isolines); break;
                        case TessPatchType.Triangles: e.AddExecutionMode(main, ExecutionMode.Triangles); break;
                        case TessPatchType.Quads: e.AddExecutionMode(main, ExecutionMode.Quads); break;
                    }

                    switch (defs.TessSpacing)
                    {
                        case TessSpacing.EqualSpacing: e.AddExecutionMode(main, ExecutionMode.SpacingEqual); break;
                        case TessSpacing.FractionalEventSpacing: e.AddExecutionMode(main, ExecutionMode.SpacingFractionalEven); break;
                        case TessSpacing.FractionalOddSpacing: e.AddExecutionMode(main, ExecutionMode.SpacingFractionalOdd); break;
                    }

                    // The Vulkan host inverts the front face, so the winding flips here too.
                    bool clockwise = defs.TessCw ^ (e.TargetApi == TargetApi.Vulkan);
                    e.AddExecutionMode(main, clockwise ? ExecutionMode.VertexOrderCw : ExecutionMode.VertexOrderCcw);
                    break;

                case ShaderStage.Geometry:
                    e.AddExecutionMode(main, defs.InputTopology switch
                    {
                        InputTopology.Points => ExecutionMode.InputPoints,
                        InputTopology.Lines => ExecutionMode.InputLines,
                        InputTopology.LinesAdjacency => ExecutionMode.InputLinesAdjacency,
                        InputTopology.Triangles => ExecutionMode.Triangles,
                        InputTopology.TrianglesAdjacency => ExecutionMode.InputTrianglesAdjacency,
                        _ => throw new InvalidOperationException($"Invalid input topology \"{defs.InputTopology}\"."),
                    });

                    e.AddExecutionMode(main, ExecutionMode.Invocations, (LiteralInteger)defs.ThreadsPerInputPrimitive);

                    e.AddExecutionMode(main, defs.OutputTopology switch
                    {
                        OutputTopology.PointList => ExecutionMode.OutputPoints,
                        OutputTopology.LineStrip => ExecutionMode.OutputLineStrip,
                        OutputTopology.TriangleStrip => ExecutionMode.OutputTriangleStrip,
                        _ => throw new InvalidOperationException($"Invalid output topology \"{defs.OutputTopology}\"."),
                    });

                    e.AddExecutionMode(main, ExecutionMode.OutputVertices, (LiteralInteger)defs.MaxOutputVertices);
                    break;

                case ShaderStage.Fragment:
                    e.AddExecutionMode(main, defs.OriginUpperLeft ? ExecutionMode.OriginUpperLeft : ExecutionMode.OriginLowerLeft);

                    if (Has(e, StorageKind.Output, IoVariable.FragmentOutputDepth))
                    {
                        e.AddExecutionMode(main, ExecutionMode.DepthReplacing);
                    }

                    if (defs.EarlyZForce)
                    {
                        e.AddExecutionMode(main, ExecutionMode.EarlyFragmentTests);
                    }

                    if ((e.Info.HelperFunctionsMask & HelperFunctionsMask.FSI) != 0 && e.Host.SupportsFragmentShaderInterlock)
                    {
                        e.AddExecutionMode(main, ExecutionMode.PixelInterlockOrderedEXT);
                    }

                    break;

                case ShaderStage.Compute:
                    e.AddExecutionMode(main, ExecutionMode.LocalSize,
                        (LiteralInteger)defs.ComputeLocalSizeX,
                        (LiteralInteger)defs.ComputeLocalSizeY,
                        (LiteralInteger)defs.ComputeLocalSizeZ);
                    break;
            }

            if (defs.TransformFeedbackEnabled && defs.LastInVertexPipeline)
            {
                e.AddExecutionMode(main, ExecutionMode.Xfb);
            }
        }

        private static ExecutionModel ExecutionModelOf(ShaderStage stage) => stage switch
        {
            ShaderStage.Compute => ExecutionModel.GLCompute,
            ShaderStage.Vertex => ExecutionModel.Vertex,
            ShaderStage.TessellationControl => ExecutionModel.TessellationControl,
            ShaderStage.TessellationEvaluation => ExecutionModel.TessellationEvaluation,
            ShaderStage.Geometry => ExecutionModel.Geometry,
            ShaderStage.Fragment => ExecutionModel.Fragment,
            _ => throw new ArgumentException($"Invalid shader stage \"{stage}\"."),
        };

        // ---- structured control flow ------------------------------------------------------------------------------------------
        //
        // If:      header ends with SelectionMerge(parent's next label) + BranchConditional(cond, if body, else/else-if or merge).
        // ElseIf:  its own nested selection: header = the else-if block's first label, own merge label, which on closing branches
        //          to the merge of the construct around it (one header per merge block). From SuperMarioWonderRecomp
        //          tools/maxwell (MIT, BelmanteGu), formerly our spirv-else-if patch; before it, every branch after the first
        //          If of a chain was unreachable.
        // DoWhile: a fresh block is the loop header (LoopMerge to the parent's next label, continue target), the body follows, and
        //          the continue block branches back to the header while the condition holds.

        private static bool IsElseOrElseIf(IAstNode node) => node is AstBlock { Type: AstBlockType.Else or AstBlockType.ElseIf };

        private static bool EndsInJump(AstBlock block) =>
            block.Last is AstOperation { Inst: IrOp.Discard or IrOp.LoopBreak or IrOp.LoopContinue or IrOp.Return };

        private static void WriteBlock(Emitter e, AstBlock root)
        {
            AstBlockVisitor visitor = new(root);
            Dictionary<AstBlock, SpvId> elseIfMerges = new();

            e.Loops.Clear();

            // Where control goes after the body of an If/ElseIf/Else block: the merge of the innermost selection.
            SpvId MergeAfter(AstBlock block)
            {
                if (block.Type == AstBlockType.ElseIf)
                {
                    return elseIfMerges[block];
                }

                if (block.Type == AstBlockType.Else && AstHelper.Previous(block) is AstBlock { Type: AstBlockType.ElseIf } previous)
                {
                    return elseIfMerges[previous];
                }

                return e.NextLabel(block.Parent);
            }

            visitor.BlockEntered += (_, args) =>
            {
                AstBlock block = args.Block;
                AstBlock parent = block.Parent;

                switch (block.Type)
                {
                    case AstBlockType.If:
                    {
                        AstBlock elseBlock = AstHelper.Next(block) is AstBlock next && IsElseOrElseIf(next) ? next : parent;
                        SpvId condition = e.Bool(block.Condition);

                        e.SelectionMerge(e.NextLabel(parent), SelectionControlMask.MaskNone);
                        e.BranchConditional(condition, e.NextLabel(block), e.NextLabel(elseBlock));
                        break;
                    }

                    case AstBlockType.ElseIf:
                    {
                        // The header is the false target of the previous If/ElseIf.
                        e.Enter(block);

                        SpvId merge = e.Label();
                        elseIfMerges[block] = merge;

                        SpvId falseTarget = AstHelper.Next(block) is AstBlock next && IsElseOrElseIf(next) ? e.NextLabel(next) : merge;
                        SpvId condition = e.Bool(block.Condition);

                        e.SelectionMerge(merge, SelectionControlMask.MaskNone);
                        e.BranchConditional(condition, e.NextLabel(block), falseTarget);
                        break;
                    }

                    case AstBlockType.DoWhile:
                    {
                        SpvId continueTarget = e.Label();
                        e.Loops.Add(block, (e.SplitBlock(), continueTarget));

                        e.LoopMerge(e.NextLabel(parent), continueTarget, LoopControlMask.MaskNone);
                        e.Branch(e.FirstLabel(block));
                        break;
                    }
                }

                e.Enter(block);
            };

            visitor.BlockLeft += (_, args) =>
            {
                AstBlock block = args.Block;

                if (block.Parent == null)
                {
                    return;
                }

                if (block.Type == AstBlockType.DoWhile)
                {
                    (SpvId header, SpvId continueTarget) = e.Loops[block];

                    e.Branch(continueTarget);
                    e.AddLabel(continueTarget);

                    SpvId condition = e.Bool(block.Condition);
                    e.BranchConditional(condition, header, e.NextLabel(block.Parent));
                }
                else if (!EndsInJump(block))
                {
                    e.Branch(MergeAfter(block));
                }

                if (AstHelper.Next(block) is AstBlock next && IsElseOrElseIf(next))
                {
                    return;
                }

                // End of an "else if" chain: close the nested selections, innermost first.
                AstBlock chain = block.Type == AstBlockType.Else ? AstHelper.Previous(block) as AstBlock : block;

                while (chain != null && chain.Type == AstBlockType.ElseIf)
                {
                    AstBlock outer = AstHelper.Previous(chain) as AstBlock;

                    e.AddLabel(elseIfMerges[chain]);
                    e.Branch(outer.Type == AstBlockType.ElseIf ? elseIfMerges[outer] : e.NextLabel(chain.Parent));

                    chain = outer;
                }

                // Continue in the parent block.
                e.Enter(block.Parent);
            };

            foreach (IAstNode node in visitor.Visit())
            {
                if (node is AstAssignment assignment)
                {
                    AstOperand dest = (AstOperand)assignment.Destination;

                    if (dest.Type is not (OperandType.LocalVariable or OperandType.Argument))
                    {
                        throw new NotImplementedException(dest.Type.ToString());
                    }

                    SpvId source = e.Get(dest.VarType, assignment.Source);
                    e.Store(dest.Type == OperandType.LocalVariable ? e.LocalPointer(dest) : e.ArgumentPointer(dest), source);
                }
                else if (node is AstOperation operation)
                {
                    Operations.Emit(e, operation);
                }
            }
        }
    }
}
