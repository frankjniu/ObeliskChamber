// A SPIR-V module being written: the sections of the logical layout (spec 2.4), result ids, and types and constants shared by
// content. Ours.
//
// Ids are handed out in the order the back end asks for them, and the declarations section is written in id order, so the same
// sequence of calls always gives the same words. Rules the back end relies on (and that keep its output what it was before this
// writer replaced Ryujinx's Spv.Generator, MIT, whose behaviour it follows):
//   - an instruction with a result gets its id when it is made; a label, a variable and a type or constant get theirs when placed;
//   - Variable() takes an id it never uses, and AddLocalVariable / AddGlobalVariable give the variable a new one;
//   - a type or constant equal to an earlier one takes the earlier one's id and is not written again (forceIdAllocation: a new type
//     even when equal, for types that must stay distinct);
//   - the extended instruction set "GLSL.std.450" is imported once, at its first use.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using static Spv.Specification;

namespace Nx.Shaders.Spirv
{
    public partial class Module
    {
        private const uint GeneratorId = 0;

        private readonly uint _version;
        private uint _bound = 1;

        private readonly List<Capability> _capabilities = [];
        private readonly List<string> _extensions = [];
        private readonly List<Instruction> _extInstImports = [];
        private readonly Dictionary<string, Instruction> _extInstByName = [];
        private AddressingModel _addressingModel = AddressingModel.Logical;
        private MemoryModel _memoryModel = MemoryModel.Simple;
        private readonly List<Instruction> _entryPoints = [];
        private readonly List<Instruction> _executionModes = [];
        private readonly List<Instruction> _debug = [];
        private readonly List<Instruction> _annotations = [];
        private readonly Dictionary<TypeKey, Instruction> _types = [];
        private readonly List<Instruction> _typeList = [];
        private readonly List<Instruction> _globals = [];
        private readonly Dictionary<ConstantKey, Instruction> _constants = [];
        private readonly List<Instruction> _constantList = [];
        private readonly List<Instruction> _functions = [];

        public Module(uint version)
        {
            _version = version;
        }

        private uint NewId() => _bound++;

        private static Instruction New(Op op, uint id = Instruction.InvalidId, Instruction resultType = null) => new(op, id, resultType);

        // an instruction with a result, written into the current function
        private Instruction Result(Op op, Instruction resultType)
        {
            Instruction i = New(op, NewId(), resultType);
            return i;
        }

        private Instruction Emit(Instruction i)
        {
            Debug.Assert(i.Opcode != Op.OpTypeInt);
            _functions.Add(i);
            return i;
        }

        // ---- sections ----

        public void AddCapability(Capability capability) => _capabilities.Add(capability);

        public void AddExtension(string extension) => _extensions.Add(extension);

        public void SetMemoryModel(AddressingModel addressingModel, MemoryModel memoryModel)
        {
            _addressingModel = addressingModel;
            _memoryModel = memoryModel;
        }

        public Instruction AddExtInstImport(string name)
        {
            if (_extInstByName.TryGetValue(name, out Instruction existing)) return existing;
            Instruction i = New(Op.OpExtInstImport);
            i.AddOperand(name);
            i.Id = NewId();
            _extInstByName.Add(name, i);
            _extInstImports.Add(i);
            return i;
        }

        public void AddEntryPoint(ExecutionModel executionModel, Instruction function, string name, params ReadOnlySpan<Instruction> interfaces)
        {
            Debug.Assert(function.Opcode == Op.OpFunction);
            Instruction i = New(Op.OpEntryPoint);
            i.AddOperand(executionModel);
            i.AddOperand(function);
            i.AddOperand(name);
            i.AddOperand(interfaces);
            _entryPoints.Add(i);
        }

        public void AddExecutionMode(Instruction function, ExecutionMode mode, params ReadOnlySpan<IOperand> parameters)
        {
            Debug.Assert(function.Opcode == Op.OpFunction);
            Instruction i = New(Op.OpExecutionMode);
            i.AddOperand(function);
            i.AddOperand(mode);
            i.AddOperand(parameters);
            _executionModes.Add(i);
        }

        public void AddLabel(Instruction label)
        {
            Debug.Assert(label.Opcode == Op.OpLabel);
            label.Id = NewId();
            Emit(label);
        }

        public void AddLocalVariable(Instruction variable)
        {
            Debug.Assert(variable.Opcode == Op.OpVariable);
            variable.Id = NewId();
            Emit(variable);
        }

        public void AddGlobalVariable(Instruction variable)
        {
            Debug.Assert(variable.Opcode == Op.OpVariable);
            variable.Id = NewId();
            _globals.Add(variable);
        }

        public void AddFunction(Instruction function) => Emit(function);

        private Instruction AddType(Instruction type, bool forceIdAllocation)
        {
            TypeKey key = new(type);
            if (!forceIdAllocation && _types.TryGetValue(key, out Instruction existing))
            {
                type.Id = existing.Id;
                return type;
            }

            type.Id = NewId();
            _types[key] = type;
            _typeList.Add(type);
            return type;
        }

        private Instruction AddConstant(Instruction constant)
        {
            ConstantKey key = new(constant);
            if (_constants.TryGetValue(key, out Instruction existing))
            {
                constant.Id = existing.Id;
                return constant;
            }

            constant.Id = NewId();
            _constants.Add(key, constant);
            _constantList.Add(constant);
            return constant;
        }

        private Instruction Debug_(Instruction i)
        {
            _debug.Add(i);
            return i;
        }

        private Instruction Annotation(Instruction i)
        {
            _annotations.Add(i);
            return i;
        }

        // ---- the module's words ----

        public byte[] Generate()
        {
            using MemoryStream stream = new(1024 + _functions.Count * 32);
            BinaryWriter w = new(stream, System.Text.Encoding.ASCII);

            w.Write(MagicNumber);
            w.Write(_version);
            w.Write(GeneratorId);
            w.Write(_bound);
            w.Write(0u);

            foreach (Capability c in _capabilities)
            {
                Instruction i = New(Op.OpCapability);
                i.AddOperand(c);
                i.Write(w);
            }

            foreach (string e in _extensions)
            {
                Instruction i = New(Op.OpExtension);
                i.AddOperand(e);
                i.Write(w);
            }

            foreach (Instruction i in _extInstImports) i.Write(w);

            Instruction memoryModel = New(Op.OpMemoryModel);
            memoryModel.AddOperand(_addressingModel);
            memoryModel.AddOperand(_memoryModel);
            memoryModel.Write(w);

            foreach (Instruction i in _entryPoints) i.Write(w);
            foreach (Instruction i in _executionModes) i.Write(w);
            foreach (Instruction i in _debug) i.Write(w);
            foreach (Instruction i in _annotations) i.Write(w);

            // types, global variables and constants interleave by id: each is declared before its first use
            List<Instruction> declarations = new(_typeList.Count + _globals.Count + _constantList.Count);
            declarations.AddRange(_typeList);
            declarations.AddRange(_globals);
            declarations.AddRange(_constantList);
            declarations.Sort((x, y) => x.Id.CompareTo(y.Id));
            foreach (Instruction i in declarations) i.Write(w);

            foreach (Instruction i in _functions) i.Write(w);

            return stream.ToArray();
        }

        // types: equal when opcode and operands are
        private readonly struct TypeKey : IEquatable<TypeKey>
        {
            private readonly Instruction _type;

            public TypeKey(Instruction type) => _type = type;

            public bool Equals(TypeKey other) => _type.Opcode == other._type.Opcode && _type.SameOperands(other._type);
            public override bool Equals(object obj) => obj is TypeKey k && Equals(k);
            public override int GetHashCode() => HashCode.Combine(_type.Opcode, _type.OperandsHash());
        }

        // constants: equal when opcode, operands and result type (its opcode and operands) are
        private readonly struct ConstantKey : IEquatable<ConstantKey>
        {
            private readonly Instruction _constant;

            public ConstantKey(Instruction constant) => _constant = constant;

            public bool Equals(ConstantKey other) =>
                _constant.Opcode == other._constant.Opcode && _constant.SameOperands(other._constant) && _constant.SameResultType(other._constant);
            public override bool Equals(object obj) => obj is ConstantKey k && Equals(k);
            public override int GetHashCode() => HashCode.Combine(_constant.Opcode, _constant.OperandsHash(), _constant.ResultTypeHash());
        }
    }
}
