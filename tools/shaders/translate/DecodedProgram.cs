// A decoded program as the front end hands it to the translator: its functions (by address), each a list of blocks of
// instructions, with what the front end collected while decoding (attribute usage, used features, clip distances written).
// Translator.EmitShader runs each instruction's emitter into the IR. The Ampere front end (ampere/frontend/AmpereTranslator.cs)
// makes one function of blocks split at branch targets, every instruction an InstOp whose emitter is a closure over the decoded
// SASS instruction.
//
// Derived from Ryujinx's Decoders/Block, DecodedFunction, DecodedProgram, InstOp, InstName and Instructions/InstEmitter (MIT,
// Copyright (c) Ryujinx Team and Contributors) with the same results: functions get ids in the same order, and an op's
// address, encoding and name give the same debug-mode comment. Only what the Ampere front end uses is kept (no call graph,
// sync targets, push ops or block splitting, which only Ryujinx's Maxwell decoder used). The names and namespaces stay.

using Ryujinx.Graphics.Shader.Instructions;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections;
using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.Instructions
{
    /// <summary>Emits one instruction into the context's IR.</summary>
    delegate void InstEmitter(EmitterContext context);
}

namespace Ryujinx.Graphics.Shader.Decoders
{
    /// <summary>
    /// Instruction names as they appear in debug-mode comments. The Ampere front end names every op Nop (its emitter
    /// decides what the instruction is).
    /// </summary>
    enum InstName : byte
    {
        Nop,
    }

    /// <summary>One instruction: address, 64-bit encoding (shown in debug-mode comments), name and emitter.</summary>
    readonly struct InstOp
    {
        public readonly ulong Address;
        public readonly ulong RawOpCode;
        public readonly InstEmitter Emitter;
        public readonly InstName Name;

        public InstOp(ulong address, ulong rawOpCode, InstName name, InstEmitter emitter)
        {
            Address = address;
            RawOpCode = rawOpCode;
            Name = name;
            Emitter = emitter;
        }
    }

    /// <summary>A run of instructions from Address to EndAddress (exclusive), entered only at the start.</summary>
    class Block
    {
        public ulong Address { get; set; }
        public ulong EndAddress { get; set; }

        public List<InstOp> OpCodes { get; }

        public Block(ulong address)
        {
            Address = address;
            OpCodes = [];
        }
    }

    class DecodedFunction
    {
        public int Id { get; set; }

        public ulong Address { get; }
        public Block[] Blocks { get; private set; }

        public DecodedFunction(ulong address)
        {
            Address = address;
            Id = -1;
        }

        public void SetBlocks(Block[] blocks)
        {
            if (Blocks != null)
            {
                throw new InvalidOperationException("Blocks have already been set.");
            }

            Blocks = blocks;
        }
    }

    readonly struct DecodedProgram : IEnumerable<DecodedFunction>
    {
        private readonly IReadOnlyDictionary<ulong, DecodedFunction> _functions;
        private readonly List<DecodedFunction> _functionsWithId;
        public int FunctionsWithIdCount => _functionsWithId.Count;

        public AttributeUsage AttributeUsage { get; }
        public FeatureFlags UsedFeatures { get; }
        public byte ClipDistancesWritten { get; }
        public int Cb1DataSize { get; }

        public DecodedProgram(
            IReadOnlyDictionary<ulong, DecodedFunction> functions,
            AttributeUsage attributeUsage,
            FeatureFlags usedFeatures,
            byte clipDistancesWritten,
            int cb1DataSize)
        {
            _functions = functions;
            _functionsWithId = [];
            AttributeUsage = attributeUsage;
            UsedFeatures = usedFeatures;
            ClipDistancesWritten = clipDistancesWritten;
            Cb1DataSize = cb1DataSize;
        }

        public DecodedFunction GetFunctionById(int id)
        {
            if ((uint)id >= (uint)_functionsWithId.Count)
            {
                throw new ArgumentOutOfRangeException(nameof(id));
            }

            return _functionsWithId[id];
        }

        public void AddFunctionAndSetId(DecodedFunction function)
        {
            function.Id = _functionsWithId.Count;
            _functionsWithId.Add(function);
        }

        public IoUsage GetIoUsage()
        {
            return new IoUsage(UsedFeatures, ClipDistancesWritten, AttributeUsage.UsedOutputAttributes);
        }

        public IEnumerator<DecodedFunction> GetEnumerator()
        {
            return _functions.Values.GetEnumerator();
        }

        IEnumerator IEnumerable.GetEnumerator()
        {
            return GetEnumerator();
        }
    }
}
