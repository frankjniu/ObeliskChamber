// The emitter context: what the Ampere front end's instruction emitters write one function's IR into. It holds the list of
// operations, a label per block address, and the program and translator being emitted.
// The stage prologue and the epilogue run before a return are in EmitterStageCode.cs; one helper per IR operation is
// in EmitterInsts.cs.
//
// Derived from Ryujinx's Translation/EmitterContext (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results: operations are added in the same order, and labels are made the first time an address is named.

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Translation
{
    partial class EmitterContext
    {
        public DecodedProgram Program { get; }
        public TranslatorContext TranslatorContext { get; }
        public ResourceManager ResourceManager { get; }

        public bool VertexAsCompute { get; }

        /// <summary>A called function (not main): returns need no stage epilogue.</summary>
        public bool IsNonMain { get; }

        public int OperationsCount => _operations.Count;

        private readonly List<Operation> _operations;
        private readonly Dictionary<ulong, Operand> _labels;

        /// <summary>A bare context, for the generated passthrough shaders: no program, no prologue.</summary>
        public EmitterContext()
        {
            _operations = [];
            _labels = new Dictionary<ulong, Operand>();
        }

        public EmitterContext(
            TranslatorContext translatorContext,
            ResourceManager resourceManager,
            DecodedProgram program,
            bool vertexAsCompute,
            bool isNonMain) : this()
        {
            TranslatorContext = translatorContext;
            ResourceManager = resourceManager;
            Program = program;
            VertexAsCompute = vertexAsCompute;
            IsNonMain = isNonMain;

            EmitStart();
        }

        public Operand Add(Instruction inst, Operand dest = null, params Operand[] sources)
        {
            _operations.Add(new Operation(inst, dest, sources));

            return dest;
        }

        public Operand Add(Instruction inst, StorageKind storageKind, Operand dest = null, params Operand[] sources)
        {
            _operations.Add(new Operation(inst, storageKind, dest, sources));

            return dest;
        }

        /// <summary>An operation with two results.</summary>
        public (Operand, Operand) Add(Instruction inst, (Operand, Operand) dest, params Operand[] sources)
        {
            Operand[] dests = [dest.Item1, dest.Item2];

            _operations.Add(new Operation(inst, 0, dests, sources));

            return dest;
        }

        public void Add(Operation operation)
        {
            _operations.Add(operation);
        }

        public void MarkLabel(Operand label)
        {
            Add(Instruction.MarkLabel, label);
        }

        /// <summary>The label of the block at address, made the first time the address is named.</summary>
        public Operand GetLabel(ulong address)
        {
            if (!_labels.TryGetValue(address, out Operand label))
            {
                label = Label();

                _labels.Add(address, label);
            }

            return label;
        }

        /// <summary>Starts the block at address: marks its label.</summary>
        public void EnterBlock(ulong address)
        {
            MarkLabel(GetLabel(address));
        }

        public Operation[] GetOperations()
        {
            return _operations.ToArray();
        }
    }
}
