// The emitter context: what the instruction emitters (Maxwell InstEmit*, the Ampere front end) write one function's IR
// into. It holds the list of operations, a label per block address (with the BRX target check a block starts with when
// an indirect branch leads to it), the program and translator being emitted and the current block and instruction.
// The stage prologue and the epilogue run before a return are in EmitterStageCode.cs; one helper per IR operation is
// in EmitterInsts.cs.
//
// Derived from Ryujinx's Translation/EmitterContext (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results: operations are added in the same order, and labels are made the first time an address is named.

using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.CompilerServices;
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

        public Block CurrBlock { get; set; }
        public InstOp CurrOp { get; set; }

        public int OperationsCount => _operations.Count;

        /// <summary>
        /// A block an indirect branch (BRX) may jump to, all reached by falling through a chain: the block checks that
        /// the selector equals its value, and goes on to the next target's block if not.
        /// </summary>
        private readonly record struct BrxTarget(Operand Selector, int ExpectedValue, ulong NextTargetAddress);

        private sealed class BlockLabel
        {
            public readonly Operand Label;
            public BrxTarget BrxTarget;

            public BlockLabel(Operand label)
            {
                Label = label;
            }
        }

        private readonly List<Operation> _operations;
        private readonly Dictionary<ulong, BlockLabel> _labels;

        /// <summary>A bare context, for the generated passthrough shaders: no program, no prologue.</summary>
        public EmitterContext()
        {
            _operations = [];
            _labels = new Dictionary<ulong, BlockLabel>();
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

        /// <summary>The current instruction's 64-bit encoding as an instruction struct.</summary>
        public T GetOp<T>() where T : unmanaged
        {
            Debug.Assert(Unsafe.SizeOf<T>() == sizeof(ulong));
            ulong op = CurrOp.RawOpCode;
            return Unsafe.As<ulong, T>(ref op);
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

        public Operand GetLabel(ulong address)
        {
            return EnsureBlockLabel(address).Label;
        }

        public void SetBrxTarget(ulong address, Operand selector, int targetValue, ulong nextTargetAddress)
        {
            BlockLabel blockLabel = EnsureBlockLabel(address);
            Debug.Assert(blockLabel.BrxTarget.Selector == null);
            blockLabel.BrxTarget = new BrxTarget(selector, targetValue, nextTargetAddress);
        }

        /// <summary>Starts the block at address: its label, then the BRX check if an indirect branch targets it.</summary>
        public void EnterBlock(ulong address)
        {
            BlockLabel blockLabel = EnsureBlockLabel(address);

            MarkLabel(blockLabel.Label);

            BrxTarget brxTarget = blockLabel.BrxTarget;

            if (brxTarget.Selector != null)
            {
                this.BranchIfFalse(GetLabel(brxTarget.NextTargetAddress), this.ICompareEqual(brxTarget.Selector, Const(brxTarget.ExpectedValue)));
            }
        }

        private BlockLabel EnsureBlockLabel(ulong address)
        {
            if (!_labels.TryGetValue(address, out BlockLabel blockLabel))
            {
                blockLabel = new BlockLabel(Label());

                _labels.Add(address, blockLabel);
            }

            return blockLabel;
        }

        public Operation[] GetOperations()
        {
            return _operations.ToArray();
        }
    }
}
