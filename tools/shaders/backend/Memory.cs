// Our SPIR-V back end: loads, stores and atomics on buffers, local and shared memory and interface variables. Output order and
// ids match Ryujinx's CodeGen/Spirv Instructions (MIT), which this replaced; see Emitter.cs.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using static Spv.Specification;
using IrOp = Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    static class Memory
    {
        public static Value Load(Emitter e, AstOperation op)
        {
            SpvId pointer = Pointer(e, op, out AggregateType type);
            return new Value(type, e.Load(e.TypeOf(type), pointer));
        }

        public static Value Store(Emitter e, AstOperation op)
        {
            SpvId pointer = Pointer(e, op, out AggregateType type);
            e.Store(pointer, e.Get(type, op.GetSource(op.SourcesCount - 1)));
            return Value.None;
        }

        /// <summary>A two-operand atomic (device scope 1, relaxed semantics 0); the value is the operation's last source.</summary>
        public static Value Atomic(Emitter e, AstOperation op, Func<SpvId, SpvId, SpvId, SpvId, SpvId, SpvId> atomic)
        {
            SpvId pointer = Pointer(e, op, out AggregateType type);
            SpvId value = e.Get(type, op.GetSource(op.SourcesCount - 1));
            SpvId scope = e.Constant(e.U32(), 1);
            SpvId semantics = e.Constant(e.U32(), 0);

            return new Value(type, atomic(e.TypeOf(type), pointer, scope, semantics, value));
        }

        /// <summary>Compare-and-swap: sources end with (compare, value).</summary>
        public static Value AtomicCompareAndSwap(Emitter e, AstOperation op)
        {
            SpvId pointer = Pointer(e, op, out AggregateType type);
            SpvId comparator = e.Get(type, op.GetSource(op.SourcesCount - 2));
            SpvId value = e.Get(type, op.GetSource(op.SourcesCount - 1));
            SpvId scope = e.Constant(e.U32(), 1);
            SpvId semantics = e.Constant(e.U32(), 0);

            return new Value(type, e.AtomicCompareExchange(e.TypeOf(type), pointer, scope, semantics, semantics, value, comparator));
        }

        /// <summary>Loads a scalar built-in input (the element type of its IR type).</summary>
        public static SpvId LoadScalarInput(Emitter e, IoVariable v)
        {
            AggregateType type = Interface.BuiltInOf(v).Type & AggregateType.ElementTypeMask;
            return e.Load(e.TypeOf(type), e.Inputs[new IoDefinition(StorageKind.Input, v)]);
        }

        private static AstOperand ConstantSource(AstOperation op, int index, string which)
        {
            if (op.GetSource(index) is AstOperand { Type: OperandType.Constant } operand)
            {
                return operand;
            }

            throw new InvalidOperationException($"{which} input of {op.Inst} with {op.StorageKind} storage must be a constant operand.");
        }

        /// <summary>
        /// The pointer an operation reads or writes. Its sources start with the storage's constant selectors (buffer binding and
        /// field, memory id, or interface variable with location and component), then the access-chain indexes, then for stores and
        /// atomics the value(s). Position, PointSize and ClipDistance are fields of the gl_PerVertex block.
        /// </summary>
        private static SpvId Pointer(Emitter e, AstOperation op, out AggregateType type)
        {
            StorageKind kind = op.StorageKind;
            StorageClass storageClass;
            SpvId baseVariable;
            int next = 0;
            IoVariable? perVertexField = null;

            switch (kind)
            {
                case StorageKind.ConstantBuffer:
                case StorageKind.StorageBuffer:
                {
                    AstOperand binding = ConstantSource(op, next++, "First");
                    AstOperand field = ConstantSource(op, next, "Second");   // also the first access-chain index

                    bool constant = kind == StorageKind.ConstantBuffer;
                    BufferDefinition buffer = (constant ? e.Properties.ConstantBuffers : e.Properties.StorageBuffers)[binding.Value];

                    storageClass = StorageClass.Uniform;
                    type = buffer.Type.Fields[field.Value].Type & AggregateType.ElementTypeMask;
                    baseVariable = (constant ? e.ConstantBuffers : e.StorageBuffers)[binding.Value];
                    break;
                }

                case StorageKind.LocalMemory:
                case StorageKind.SharedMemory:
                {
                    AstOperand id = ConstantSource(op, next++, "First");
                    bool local = kind == StorageKind.LocalMemory;

                    storageClass = local ? StorageClass.Private : StorageClass.Workgroup;
                    type = (local ? e.Properties.LocalMemories : e.Properties.SharedMemories)[id.Value].Type & AggregateType.ElementTypeMask;
                    baseVariable = (local ? e.LocalMemories : e.SharedMemories)[id.Value];
                    break;
                }

                case StorageKind.Input:
                case StorageKind.InputPerPatch:
                case StorageKind.Output:
                case StorageKind.OutputPerPatch:
                {
                    IoVariable v = (IoVariable)ConstantSource(op, next++, "First").Value;
                    bool isOutput = kind.IsOutput();
                    int location = 0;
                    int component = 0;

                    if (e.Definitions.HasPerLocationInputOrOutput(v, isOutput))
                    {
                        location = ConstantSource(op, next++, "Second").Value;

                        if (op.SourcesCount > next &&
                            op.GetSource(next) is AstOperand { Type: OperandType.Constant } element &&
                            e.Definitions.HasPerLocationInputOrOutputComponent(v, location, element.Value, isOutput))
                        {
                            component = element.Value;
                            next++;
                        }
                    }

                    if (v == IoVariable.UserDefined)
                    {
                        type = e.Definitions.GetUserDefinedType(location, isOutput);
                    }
                    else if (v == IoVariable.FragmentOutputColor)
                    {
                        type = e.Definitions.GetFragmentOutputColorType(location);
                    }
                    else
                    {
                        type = Interface.BuiltInOf(v).Type;

                        if (Interface.InPerVertexBlock(v))
                        {
                            perVertexField = v;
                            v = IoVariable.Position;   // the block is registered under Position
                        }
                    }

                    type &= AggregateType.ElementTypeMask;
                    storageClass = isOutput ? StorageClass.Output : StorageClass.Input;
                    baseVariable = Interface.VariablesOf(e, isOutput, kind.IsPerPatch())[new IoDefinition(kind, v, location, component)];
                    break;
                }

                default:
                    throw new InvalidOperationException($"Invalid storage kind {kind}.");
            }

            bool hasValue = op.Inst == IrOp.Store || op.Inst.IsAtomic();
            int indexCount = (hasValue ? op.SourcesCount - 1 : op.SourcesCount) - next;
            List<SpvId> indexes = new();

            if (perVertexField.HasValue)
            {
                int field = Interface.PerVertexField(perVertexField.Value);

                if (Interface.PerVertexBlockIsArray(kind, e.Definitions.Stage))
                {
                    if (indexCount < 1)
                    {
                        throw new InvalidOperationException($"{op.Inst} of {perVertexField.Value} needs a vertex index.");
                    }

                    indexes.Add(e.S32(op.GetSource(next++)));   // vertex
                    indexes.Add(e.Constant(e.S32(), field));
                }
                else
                {
                    indexes.Add(e.Constant(e.S32(), field));
                }

                while (indexes.Count < indexCount + 1)
                {
                    indexes.Add(e.S32(op.GetSource(next++)));
                }

                return e.AccessChain(e.TypePointer(storageClass, e.TypeOf(type)), baseVariable, indexes.ToArray());
            }

            if (op.Inst == IrOp.AtomicCompareAndSwap)
            {
                indexCount--;   // two values at the end
            }

            if (indexCount < 0)
            {
                throw new InvalidOperationException($"{op.Inst} with {kind} storage has too few sources.");
            }

            if (indexCount == 0)
            {
                return baseVariable;
            }

            for (int i = 0; i < indexCount; i++)
            {
                indexes.Add(e.S32(op.GetSource(next++)));
            }

            return e.AccessChain(e.TypePointer(storageClass, e.TypeOf(type)), baseVariable, indexes.ToArray());
        }
    }
}
