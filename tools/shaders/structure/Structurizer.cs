// Our structurizer: the translator's IR (basic blocks of operations, per function) to the structured AST our SPIR-V back end
// (../backend) reads: nested if/else/else-if and do-while blocks, typed locals, assignments. Phi nodes become copies, branches
// become blocks where they nest and gotos (later eliminated, GotoElimination.cs) where they don't, then expressions used once are
// folded into their use (Cleanup.cs).
//
// Replaced Ryujinx's StructuredProgram, StructuredProgramContext, PhiFunctions, GotoElimination and AstOptimizer
// (MIT, Copyright (c) Ryujinx Team and Contributors), with output byte-identical to them, including our former spirv-call-args
// change. The AST node types (AstBlock, AstOperation, ...) are still Ryujinx's. Byte-identical needs the same AST and the same
// order of function locals: StructuredFunction.Locals is a HashSet whose enumeration order is the order of Add calls with freed
// slots reused after Remove, so every local is added and removed in the order the code it replaced did.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Numerics;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;

namespace Nx.Shaders.Structure
{
    static class Structurizer
    {
        // Function parameters and return values are all S32 for now.
        private const AggregateType ParameterType = AggregateType.S32;

        public static StructuredProgramInfo Build(
            IReadOnlyList<Function> functions,
            AttributeUsage attributeUsage,
            ShaderDefinitions definitions,
            ResourceManager resourceManager,
            TargetLanguage targetLanguage,
            bool debugMode)
        {
            Builder b = new(attributeUsage, definitions, resourceManager);

            foreach (Function function in functions)
            {
                BasicBlock[] blocks = function.Blocks;

                AggregateType[] inArguments = new AggregateType[function.InArgumentsCount];
                AggregateType[] outArguments = new AggregateType[function.OutArgumentsCount];
                Array.Fill(inArguments, ParameterType);
                Array.Fill(outArguments, ParameterType);

                b.BeginFunction(blocks.Length, function.Name, function.ReturnsValue ? ParameterType : AggregateType.Void, inArguments, outArguments);

                RemovePhis(blocks);

                foreach (BasicBlock block in blocks)
                {
                    b.EnterBlock(block);

                    for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                    {
                        Operation operation = (Operation)node.Value;

                        if (operation.Inst is IrOp.Branch or IrOp.BranchIfFalse or IrOp.BranchIfTrue)
                        {
                            b.LeaveBlock(block, operation);
                        }
                        else
                        {
                            AddOperation(b, operation, targetLanguage, functions);
                        }
                    }
                }

                GotoElimination.Run(b.Gotos);
                Cleanup.Run(b.Function, debugMode);

                b.EndFunction();
            }

            return b.Info;
        }

        /// <summary>
        /// Out of SSA: each phi gets a fresh variable, written by a copy at the end of every predecessor and read by a copy that
        /// takes the phi's place.
        /// </summary>
        private static void RemovePhis(BasicBlock[] blocks)
        {
            foreach (BasicBlock block in blocks)
            {
                LinkedListNode<INode> node = block.Operations.First;

                while (node != null)
                {
                    LinkedListNode<INode> next = node.Next;

                    if (node.Value is PhiNode phi)
                    {
                        Operand temp = OperandHelper.Local();

                        for (int i = 0; i < phi.SourcesCount; i++)
                        {
                            phi.GetBlock(i).Append(new Operation(IrOp.Copy, temp, phi.GetSource(i)));
                        }

                        next = block.Operations.AddAfter(node, new Operation(IrOp.Copy, phi.Dest, temp)).Next;
                        block.Operations.Remove(node);
                    }

                    node = next;
                }
            }
        }

        private static void AddOperation(Builder b, Operation operation, TargetLanguage targetLanguage, IReadOnlyList<Function> functions)
        {
            IrOp inst = operation.Inst;

            RecordInterfaceUse(b, operation);

            bool vectorResult = inst is IrOp.ImageLoad or IrOp.TextureSample;
            int sourcesCount = operation.SourcesCount;
            int extraDests = operation.DestsCount != 0 && !vectorResult ? operation.DestsCount - 1 : 0;

            // Sources, then the extra destinations (written through, as out arguments).
            IAstNode[] sources = new IAstNode[sourcesCount + extraDests];

            if (inst == IrOp.Call && targetLanguage == TargetLanguage.Spirv)
            {
                // SPIR-V passes arguments by pointer: every input argument is copied to a fresh local first (as glslang does).
                Operand target = operation.GetSource(0);
                Debug.Assert(target.Type == OperandType.Constant);

                sources[0] = new AstOperand(OperandType.Constant, target.Value);
                int inArguments = functions[target.Value].InArgumentsCount;

                for (int i = 1; i < sourcesCount; i++)
                {
                    IAstNode source = b.OperandOrCbLoad(operation.GetSource(i));

                    if (i - 1 < inArguments)
                    {
                        AstOperand copy = b.NewTemp(ParameterType);
                        b.Add(new AstAssignment(copy, source));
                        sources[i] = copy;
                    }
                    else
                    {
                        sources[i] = source;
                    }
                }
            }
            else
            {
                for (int i = 0; i < sourcesCount; i++)
                {
                    sources[i] = b.OperandOrCbLoad(operation.GetSource(i));
                }
            }

            for (int i = 0; i < extraDests; i++)
            {
                AstOperand dest = b.Operand(operation.GetDest(1 + i));
                dest.VarType = InstructionInfo.GetSrcVarType(inst, sourcesCount + i);
                sources[sourcesCount + i] = dest;
            }

            AstOperation NewOperation(IrOp op) => operation is TextureOperation t
                ? new AstTextureOperation(op, t.Type, t.Format, t.Flags, t.Set, t.Binding, t.SamplerSet, t.SamplerBinding, t.Index, sources)
                : new AstOperation(op, operation.StorageKind, operation.ForcePrecise, operation.Index, sources, sourcesCount);

            int components = BitOperations.PopCount((uint)operation.Index);

            if (vectorResult && components > 1)
            {
                // Several components: the operation writes one vector temporary, and each destination extracts its component.
                AggregateType elementType = operation is TextureOperation { Inst: IrOp.ImageLoad } imageLoad
                    ? imageLoad.Format.GetComponentType()
                    : InstructionInfo.GetDestVarType(inst);

                AstOperation source = NewOperation(inst);
                AggregateType vectorType = elementType | components switch
                {
                    2 => AggregateType.Vector2,
                    3 => AggregateType.Vector3,
                    4 => AggregateType.Vector4,
                    _ => 0,
                };

                AstOperand vector = b.NewTemp(vectorType);
                b.Add(new AstAssignment(vector, source));

                for (int i = 0; i < operation.DestsCount; i++)
                {
                    AstOperand dest = b.Operand(operation.GetDest(i));
                    dest.VarType = elementType;

                    b.Add(new AstAssignment(dest, new AstOperation(IrOp.VectorExtract, StorageKind.None, false,
                        [vector, new AstOperand(OperandType.Constant, i)], 2)));
                }
            }
            else if (operation.Dest != null)
            {
                AstOperand dest = b.Operand(operation.Dest);

                // Bitwise operations on booleans only become logical operations (short-circuit, and they stay bool).
                if (IsBitwise(inst) && AllOperandsOfType(sources, AggregateType.Bool))
                {
                    inst = inst switch
                    {
                        IrOp.BitwiseAnd => IrOp.LogicalAnd,
                        IrOp.BitwiseExclusiveOr => IrOp.LogicalExclusiveOr,
                        IrOp.BitwiseNot => IrOp.LogicalNot,
                        _ => IrOp.LogicalOr,
                    };
                }

                bool isSelect = inst == IrOp.ConditionalSelect;
                bool isCopy = inst == IrOp.Copy;

                if (isSelect || isCopy)
                {
                    // Untyped results take the type their uses want.
                    AggregateType type = TypeFromUses(operation.Dest);

                    if (isSelect && type == AggregateType.FP32)
                    {
                        inst |= IrOp.FP32;
                    }

                    dest.VarType = type;
                }
                else
                {
                    dest.VarType = InstructionInfo.GetDestVarType(inst);
                }

                IAstNode source;

                if (operation is TextureOperation texture)
                {
                    if (texture.Inst == IrOp.ImageLoad)
                    {
                        dest.VarType = texture.Format.GetComponentType();
                    }

                    source = NewOperation(inst);
                }
                else
                {
                    source = isCopy ? sources[0] : NewOperation(inst);
                }

                b.Add(new AstAssignment(dest, source));
            }
            else if (inst == IrOp.Comment)
            {
                b.Add(new AstComment(((CommentNode)operation).Comment));
            }
            else
            {
                b.Add(NewOperation(inst));
            }

            // NVIDIA-specific operations the back end emulates with helper code.
            b.Info.HelperFunctionsMask |= operation.Inst switch
            {
                IrOp.MultiplyHighS32 => HelperFunctionsMask.MultiplyHighS32,
                IrOp.MultiplyHighU32 => HelperFunctionsMask.MultiplyHighU32,
                IrOp.SwizzleAdd => HelperFunctionsMask.SwizzleAdd,
                IrOp.FSIBegin or IrOp.FSIEnd => HelperFunctionsMask.FSI,
                _ => 0,
            };
        }

        /// <summary>Records the interface variables loads and stores use, and the constant buffers loads read directly.</summary>
        private static void RecordInterfaceUse(Builder b, Operation operation)
        {
            if (operation.Inst is not (IrOp.Load or IrOp.Store))
            {
                return;
            }

            StorageKind kind = operation.StorageKind;

            if (kind.IsInputOrOutput())
            {
                IoVariable v = (IoVariable)operation.GetSource(0).Value;
                bool isOutput = kind.IsOutput();
                int location = 0;
                int component = 0;

                if (b.Definitions.HasPerLocationInputOrOutput(v, isOutput))
                {
                    location = operation.GetSource(1).Value;

                    if (operation.SourcesCount > 2 &&
                        operation.GetSource(2).Type == OperandType.Constant &&
                        b.Definitions.HasPerLocationInputOrOutputComponent(v, location, operation.GetSource(2).Value, isOutput))
                    {
                        component = operation.GetSource(2).Value;
                    }
                }

                b.Info.IoDefinitions.Add(new IoDefinition(kind, v, location, component));
            }
            else if (kind == StorageKind.ConstantBuffer && operation.GetSource(0).Type == OperandType.Constant)
            {
                b.Resources.SetUsedConstantBufferBinding(operation.GetSource(0).Value);
            }
        }

        private static bool IsBitwise(IrOp inst) =>
            inst is IrOp.BitwiseAnd or IrOp.BitwiseExclusiveOr or IrOp.BitwiseNot or IrOp.BitwiseOr;

        private static bool AllOperandsOfType(IAstNode[] nodes, AggregateType type)
        {
            foreach (IAstNode node in nodes)
            {
                if (node is not AstOperand operand || operand.VarType != type)
                {
                    return false;
                }
            }

            return true;
        }

        /// <summary>
        /// The type an untyped result (copy, select) should have: the type its first typed use reads it as, following copies into
        /// other locals breadth first; S32 if nothing says. (As before, a use list is abandoned at its first copy into a new local.)
        /// </summary>
        private static AggregateType TypeFromUses(Operand value)
        {
            HashSet<Operand> seen = new() { value };
            Queue<Operand> pending = new();
            pending.Enqueue(value);

            while (pending.TryDequeue(out Operand operand))
            {
                foreach (INode node in operand.UseOps)
                {
                    if (node is not Operation use)
                    {
                        continue;
                    }

                    if (use.Inst == IrOp.Copy)
                    {
                        if (use.Dest.Type != OperandType.LocalVariable)
                        {
                            return OperandInfo.GetVarType(use.Dest.Type);
                        }

                        if (seen.Add(use.Dest))
                        {
                            pending.Enqueue(use.Dest);
                            break;
                        }
                    }
                    else
                    {
                        for (int i = 0; i < use.SourcesCount; i++)
                        {
                            if (use.GetSource(i) == operand)
                            {
                                return InstructionInfo.GetSrcVarType(use.Inst, i);
                            }
                        }
                    }
                }
            }

            return AggregateType.S32;
        }
    }
}
