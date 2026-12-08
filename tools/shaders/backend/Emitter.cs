// Our SPIR-V back end: the emitter, one per shader. It is the module being written (our writer, ../spirv) plus what the back end
// needs while walking the program: the translator's inputs, the declared resources and interface variables, the current function's
// locals and arguments, a label per structured block, and the way IR values become SPIR-V values of a wanted type.
//
// The back end replaced Ryujinx's CodeGen/Spirv (MIT, Copyright (c) Ryujinx Team and Contributors), whose output it reproduces
// byte for byte: every SPIR-V type, constant and result id is created in the same order as there. Keep that order when changing
// code here unless the change is meant to alter translated shaders (then bump SHADER_TRANSLATOR_VERSION, see ../README.md).

using Nx.Shaders.Spirv;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.CodeGen;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    /// <summary>An IR value turned into SPIR-V: the value and the IR type it has. <see cref="None"/> for operations without a result.</summary>
    readonly record struct Value(AggregateType Type, SpvId Id)
    {
        public static Value None => new(AggregateType.Invalid, null);
    }

    /// <summary>A sampled texture or sampler binding.</summary>
    sealed record SamplerBinding(SpvId ImageType, SpvId SampledImageType, SpvId ElementPointerType, SpvId Variable, bool IsArray, SamplerType Type);

    /// <summary>A storage image binding.</summary>
    sealed record ImageBinding(SpvId ImageType, SpvId ElementPointerType, SpvId Variable, bool IsArray);

    sealed class Emitter : Module
    {
        private const uint SpirvVersion = (1u << 16) | (3u << 8);   // SPIR-V 1.3

        public StructuredProgramInfo Info { get; }
        public ShaderDefinitions Definitions { get; }
        public ShaderProperties Properties { get; }
        public AttributeUsage AttributeUsage { get; }
        public HostCapabilities Host { get; }
        public ILogger Logger { get; }
        public TargetApi TargetApi { get; }

        // Resources, keyed as the IR names them.
        public readonly Dictionary<int, SpvId> ConstantBuffers = new();
        public readonly Dictionary<int, SpvId> StorageBuffers = new();
        public readonly Dictionary<int, SpvId> LocalMemories = new();
        public readonly Dictionary<int, SpvId> SharedMemories = new();
        public readonly Dictionary<SetBindingPair, SamplerBinding> Samplers = new();
        public readonly Dictionary<SetBindingPair, ImageBinding> Images = new();

        // Interface variables. Their insertion order is the entry point's interface order.
        public readonly Dictionary<IoDefinition, SpvId> Inputs = new();
        public readonly Dictionary<IoDefinition, SpvId> Outputs = new();
        public readonly Dictionary<IoDefinition, SpvId> InputsPerPatch = new();
        public readonly Dictionary<IoDefinition, SpvId> OutputsPerPatch = new();

        private readonly List<(StructuredFunction Function, SpvId Id)> _functions = new();
        private readonly Dictionary<AstOperand, SpvId> _locals = new();
        private readonly Dictionary<int, SpvId> _arguments = new();
        private readonly Dictionary<AstBlock, BlockLabels> _blockLabels = new();
        private bool _nonUniformDeclared;

        // State of the function being written.
        public StructuredFunction CurrentFunction { get; private set; }
        public bool InMain { get; private set; }
        public bool MayHaveReturned { get; set; }
        public AstBlock Block { get; private set; }
        public Dictionary<AstBlock, (SpvId Body, SpvId Continue)> Loops { get; } = new();

        public Emitter(StructuredProgramInfo info, CodeGenParameters parameters) : base(SpirvVersion)
        {
            Info = info;
            Definitions = parameters.Definitions;
            Properties = parameters.Properties;
            AttributeUsage = parameters.AttributeUsage;
            Host = parameters.HostCapabilities;
            Logger = parameters.Logger;
            TargetApi = parameters.TargetApi;
        }

        // ---- functions -------------------------------------------------------------------------------------------------------

        public void AddFunctionDeclaration(StructuredFunction function, SpvId id) => _functions.Add((function, id));

        public (StructuredFunction Function, SpvId Id) GetFunction(int index) => _functions[index];

        public void BeginFunction(int index)
        {
            CurrentFunction = _functions[index].Function;
            InMain = index == 0;
            MayHaveReturned = false;
            _locals.Clear();
            _arguments.Clear();
        }

        public void AddLocal(AstOperand local, SpvId variable) => _locals.Add(local, variable);

        public void AddArgument(int index, SpvId parameter) => _arguments.Add(index, parameter);

        public SpvId LocalPointer(AstOperand local) => _locals[local];

        public SpvId ArgumentPointer(AstOperand argument) => _arguments[argument.Value];

        public SpvId[] EntryPointInterface()
        {
            List<SpvId> all = new();
            all.AddRange(Inputs.Values);
            all.AddRange(Outputs.Values);
            all.AddRange(InputsPerPatch.Values);
            all.AddRange(OutputsPerPatch.Values);
            return all.ToArray();
        }

        // ---- labels of structured blocks ---------------------------------------------------------------------------------------
        // A block is entered once at its start and once more after each child construct closes, so it owns a list of labels: the
        // n-th entry starts the n-th piece. Branches to "after this construct" target the parent's next, not yet placed, label.

        private sealed class BlockLabels
        {
            private readonly List<SpvId> _labels = new();
            public int Entered;

            public SpvId At(Emitter e, int index)
            {
                while (_labels.Count <= index)
                {
                    _labels.Add(e.Label());
                }

                return _labels[index];
            }
        }

        private BlockLabels LabelsOf(AstBlock block)
        {
            if (!_blockLabels.TryGetValue(block, out BlockLabels labels))
            {
                labels = new BlockLabels();
                _blockLabels.Add(block, labels);
            }

            return labels;
        }

        /// <summary>Places the block's next label and makes it the current block.</summary>
        public void Enter(AstBlock block)
        {
            Block = block;
            BlockLabels labels = LabelsOf(block);
            AddLabel(labels.At(this, labels.Entered++));
        }

        public SpvId FirstLabel(AstBlock block) => LabelsOf(block).At(this, 0);

        public SpvId NextLabel(AstBlock block)
        {
            BlockLabels labels = LabelsOf(block);
            return labels.At(this, labels.Entered);
        }

        /// <summary>Ends the current SPIR-V block with a branch into a new one.</summary>
        public SpvId SplitBlock()
        {
            SpvId label = Label();
            Branch(label);
            AddLabel(label);
            return label;
        }

        // ---- non-uniform resource indexing ------------------------------------------------------------------------------------

        public void MarkNonUniform(SpvId value)
        {
            if (!Host.SupportsShaderNonUniformIndexing)
            {
                return;
            }

            if (!_nonUniformDeclared)
            {
                AddExtension("SPV_EXT_descriptor_indexing");
                AddCapability(Spv.Specification.Capability.ShaderNonUniform);
                AddCapability(Spv.Specification.Capability.SampledImageArrayNonUniformIndexing);
                AddCapability(Spv.Specification.Capability.StorageImageArrayNonUniformIndexing);
                _nonUniformDeclared = true;
            }

            Decorate(value, Spv.Specification.Decoration.NonUniform);
        }

        // ---- types -----------------------------------------------------------------------------------------------------------

        public SpvId S32() => TypeInt(32, true);
        public SpvId U32() => TypeInt(32, false);
        public SpvId F32() => TypeFloat(32);
        public SpvId F64() => TypeFloat(64);
        public SpvId Bool() => TypeBool();

        /// <summary>The SPIR-V type of an IR type. Arrays get <paramref name="length"/> elements, or are runtime arrays at 0.</summary>
        public SpvId TypeOf(AggregateType type, int length = 1)
        {
            if ((type & AggregateType.Array) != 0)
            {
                SpvId element = TypeOf(type & ~AggregateType.Array);
                return length > 0 ? TypeArray(element, Constant(U32(), length)) : TypeRuntimeArray(element);
            }

            AggregateType count = type & AggregateType.ElementCountMask;

            if (count != 0)
            {
                int n = count switch
                {
                    AggregateType.Vector2 => 2,
                    AggregateType.Vector3 => 3,
                    AggregateType.Vector4 => 4,
                    _ => 1,
                };

                return TypeVector(TypeOf(type & ~AggregateType.ElementCountMask), n);
            }

            return type switch
            {
                AggregateType.Void => TypeVoid(),
                AggregateType.Bool => Bool(),
                AggregateType.FP32 => F32(),
                AggregateType.FP64 => F64(),
                AggregateType.S32 => S32(),
                AggregateType.U32 => U32(),
                _ => throw new ArgumentException($"Invalid attribute type \"{type}\"."),
            };
        }

        // ---- values ----------------------------------------------------------------------------------------------------------

        public SpvId F32(IAstNode node) => Get(AggregateType.FP32, node);
        public SpvId F64(IAstNode node) => Get(AggregateType.FP64, node);
        public SpvId S32(IAstNode node) => Get(AggregateType.S32, node);
        public SpvId U32(IAstNode node) => Get(AggregateType.U32, node);
        public SpvId Bool(IAstNode node) => Get(AggregateType.Bool, node);

        /// <summary>The value of an IR node as <paramref name="type"/>, emitting the operation that computes it if it is one.</summary>
        public SpvId Get(AggregateType type, IAstNode node)
        {
            if (node is AstOperation operation)
            {
                Value v = Operations.Emit(this, operation);
                return Convert(type, v.Type, v.Id);
            }

            if (node is AstOperand operand)
            {
                return operand.Type switch
                {
                    OperandType.Argument => Convert(type, operand.VarType, Load(TypeOf(operand.VarType), ArgumentPointer(operand))),
                    OperandType.Constant => ConstantOf(type, operand.Value),
                    OperandType.LocalVariable => Convert(type, operand.VarType, Load(TypeOf(operand.VarType), LocalPointer(operand))),
                    OperandType.Undefined => Zero(type),
                    _ => throw new ArgumentException($"Invalid operand type \"{operand.Type}\"."),
                };
            }

            throw new NotImplementedException(node.GetType().Name);
        }

        /// <summary>The value of an IR node in its own type (operations and locals only).</summary>
        public Value GetAsIs(IAstNode node)
        {
            if (node is AstOperation operation)
            {
                return Operations.Emit(this, operation);
            }

            if (node is AstOperand { Type: OperandType.LocalVariable } local)
            {
                return new Value(local.VarType, Load(TypeOf(local.VarType), LocalPointer(local)));
            }

            if (node is AstOperand other)
            {
                throw new ArgumentException($"Invalid operand type \"{other.Type}\".");
            }

            throw new NotImplementedException(node.GetType().Name);
        }

        private SpvId Zero(AggregateType type) => type switch
        {
            AggregateType.Bool => ConstantFalse(Bool()),
            AggregateType.FP32 => Constant(F32(), 0f),
            AggregateType.FP64 => Constant(F64(), 0d),
            _ => Constant(TypeOf(type), 0),
        };

        /// <summary>An IR constant (32 raw bits) as <paramref name="type"/>; FP64 constants are the FP32 value widened.</summary>
        private SpvId ConstantOf(AggregateType type, int bits) => type switch
        {
            AggregateType.Bool => bits != 0 ? ConstantTrue(Bool()) : ConstantFalse(Bool()),
            AggregateType.FP32 => Constant(F32(), BitConverter.Int32BitsToSingle(bits)),
            AggregateType.FP64 => Constant(F64(), (double)BitConverter.Int32BitsToSingle(bits)),
            AggregateType.S32 => Constant(S32(), bits),
            AggregateType.U32 => Constant(U32(), (uint)bits),
            _ => throw new ArgumentException($"Invalid type \"{type}\"."),
        };

        /// <summary>
        /// Reinterprets a value of IR type <paramref name="from"/> as <paramref name="to"/>: bool to integer is IR true/false
        /// (-1/0), integer to bool is "not zero", everything else a bitcast.
        /// </summary>
        public SpvId Convert(AggregateType to, AggregateType from, SpvId value)
        {
            if (to == from)
            {
                return value;
            }

            if (to == AggregateType.Bool)
            {
                return INotEqual(Bool(), Convert(AggregateType.S32, from, value), Constant(S32(), 0));
            }

            if (from == AggregateType.Bool)
            {
                SpvId isTrue = Constant(S32(), IrConsts.True);
                SpvId isFalse = Constant(S32(), IrConsts.False);
                return Convert(to, AggregateType.S32, Select(S32(), value, isTrue, isFalse));
            }

            return Bitcast(TypeOf(to, 1), value);
        }
    }
}
