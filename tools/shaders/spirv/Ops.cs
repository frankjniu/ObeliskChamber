// The SPIR-V instructions the translator's back end emits, one method each, operands in the order the SPIR-V specification gives
// them (unified spec, "Instructions"; GLSL.std.450 for the Glsl* ones). Only what the back end uses is here: add an instruction
// when the back end needs a new one. Optional operands use int.MaxValue as "absent", as the back end passes them. Ours.
using System;
using static Spv.Specification;

namespace Nx.Shaders.Spirv
{
    public partial class Module
    {
        private const int Absent = int.MaxValue;

        // ---- helpers: an instruction with a result type and id, emitted into the current function ----

        private Instruction R(Op op, Instruction type, Instruction a)
        {
            Instruction i = Result(op, type);
            i.AddOperand(a);
            return Emit(i);
        }

        private Instruction R(Op op, Instruction type, Instruction a, Instruction b)
        {
            Instruction i = Result(op, type);
            i.AddOperand(a);
            i.AddOperand(b);
            return Emit(i);
        }

        private Instruction R(Op op, Instruction type, Instruction a, Instruction b, Instruction c)
        {
            Instruction i = Result(op, type);
            i.AddOperand(a);
            i.AddOperand(b);
            i.AddOperand(c);
            return Emit(i);
        }

        private Instruction R(Op op, Instruction type, Instruction a, Instruction b, Instruction c, Instruction d)
        {
            Instruction i = Result(op, type);
            i.AddOperand(a);
            i.AddOperand(b);
            i.AddOperand(c);
            i.AddOperand(d);
            return Emit(i);
        }

        // no result
        private Instruction V(Op op, params ReadOnlySpan<Instruction> operands)
        {
            Instruction i = New(op);
            i.AddOperand(operands);
            return Emit(i);
        }

        // GLSL.std.450 extended instructions
        public Instruction ExtInst(Instruction resultType, Instruction set, LiteralInteger instruction, params ReadOnlySpan<IOperand> parameters)
        {
            Instruction i = Result(Op.OpExtInst, resultType);
            i.AddOperand(set);
            i.AddOperand(instruction);
            i.AddOperand(parameters);
            return Emit(i);
        }

        private Instruction Glsl(int number, Instruction type, params ReadOnlySpan<IOperand> args) =>
            ExtInst(type, AddExtInstImport("GLSL.std.450"), number, args);

        // image instructions: image operands mask, then its ids (the mask always present when `maskRequired`)
        private Instruction ImageOp(Op op, Instruction type, ReadOnlySpan<Instruction> fixedOperands, ImageOperandsMask mask, bool maskRequired,
                                    ReadOnlySpan<Instruction> ids)
        {
            Instruction i = type != null ? Result(op, type) : New(op);
            i.AddOperand(fixedOperands);
            if (maskRequired || mask != (ImageOperandsMask)Absent) i.AddOperand(mask);
            if (mask != (ImageOperandsMask)Absent) i.AddOperand(ids);
            return Emit(i);
        }

        // ---- types (shared by content) ----

        public Instruction TypeVoid(bool forceIdAllocation = false) => AddType(New(Op.OpTypeVoid), forceIdAllocation);
        public Instruction TypeBool(bool forceIdAllocation = false) => AddType(New(Op.OpTypeBool), forceIdAllocation);
        public Instruction TypeSampler(bool forceIdAllocation = false) => AddType(New(Op.OpTypeSampler), forceIdAllocation);

        public Instruction TypeInt(LiteralInteger width, LiteralInteger signedness, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeInt);
            i.AddOperand(width);
            i.AddOperand(signedness);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeFloat(LiteralInteger width, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeFloat);
            i.AddOperand(width);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeVector(Instruction componentType, LiteralInteger componentCount, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeVector);
            i.AddOperand(componentType);
            i.AddOperand(componentCount);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeImage(Instruction sampledType, Dim dim, LiteralInteger depth, LiteralInteger arrayed, LiteralInteger mS, LiteralInteger sampled,
                                     ImageFormat imageFormat, AccessQualifier accessQualifier = (AccessQualifier)Absent, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeImage);
            i.AddOperand(sampledType);
            i.AddOperand(dim);
            i.AddOperand(depth);
            i.AddOperand(arrayed);
            i.AddOperand(mS);
            i.AddOperand(sampled);
            i.AddOperand(imageFormat);
            if (accessQualifier != (AccessQualifier)Absent) i.AddOperand(accessQualifier);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeSampledImage(Instruction imageType, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeSampledImage);
            i.AddOperand(imageType);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeArray(Instruction elementType, Instruction length, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeArray);
            i.AddOperand(elementType);
            i.AddOperand(length);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeRuntimeArray(Instruction elementType, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypeRuntimeArray);
            i.AddOperand(elementType);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeStruct(bool forceIdAllocation, params ReadOnlySpan<Instruction> members)
        {
            Instruction i = New(Op.OpTypeStruct);
            i.AddOperand(members);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypePointer(StorageClass storageClass, Instruction type, bool forceIdAllocation = false)
        {
            Instruction i = New(Op.OpTypePointer);
            i.AddOperand(storageClass);
            i.AddOperand(type);
            return AddType(i, forceIdAllocation);
        }

        public Instruction TypeFunction(Instruction returnType, bool forceIdAllocation, params ReadOnlySpan<Instruction> parameters)
        {
            Instruction i = New(Op.OpTypeFunction);
            i.AddOperand(returnType);
            i.AddOperand(parameters);
            return AddType(i, forceIdAllocation);
        }

        // ---- constants (shared by content and type) ----

        public Instruction Constant(Instruction resultType, LiteralInteger value)
        {
            Instruction i = New(Op.OpConstant, Instruction.InvalidId, resultType);
            i.AddOperand(value);
            return AddConstant(i);
        }

        public Instruction ConstantTrue(Instruction resultType) => AddConstant(New(Op.OpConstantTrue, Instruction.InvalidId, resultType));
        public Instruction ConstantFalse(Instruction resultType) => AddConstant(New(Op.OpConstantFalse, Instruction.InvalidId, resultType));

        public Instruction ConstantComposite(Instruction resultType, params ReadOnlySpan<Instruction> constituents)
        {
            Instruction i = New(Op.OpConstantComposite, Instruction.InvalidId, resultType);
            i.AddOperand(constituents);
            return AddConstant(i);
        }

        // ---- debug names and decorations ----

        public Instruction Name(Instruction target, string name)
        {
            Instruction i = New(Op.OpName);
            i.AddOperand(target);
            i.AddOperand(name);
            return Debug_(i);
        }

        public Instruction MemberName(Instruction type, LiteralInteger member, string name)
        {
            Instruction i = New(Op.OpMemberName);
            i.AddOperand(type);
            i.AddOperand(member);
            i.AddOperand(name);
            return Debug_(i);
        }

        public Instruction Decorate(Instruction target, Decoration decoration) => Decorate(target, decoration, ReadOnlySpan<IOperand>.Empty);

        public Instruction Decorate(Instruction target, Decoration decoration, IOperand parameter) => Decorate(target, decoration, [parameter]);

        public Instruction Decorate(Instruction target, Decoration decoration, params ReadOnlySpan<IOperand> parameters)
        {
            Instruction i = New(Op.OpDecorate);
            i.AddOperand(target);
            i.AddOperand(decoration);
            i.AddOperand(parameters);
            return Annotation(i);
        }

        public Instruction MemberDecorate(Instruction structureType, LiteralInteger member, Decoration decoration) =>
            MemberDecorate(structureType, member, decoration, ReadOnlySpan<IOperand>.Empty);

        public Instruction MemberDecorate(Instruction structureType, LiteralInteger member, Decoration decoration, IOperand parameter) =>
            MemberDecorate(structureType, member, decoration, [parameter]);

        public Instruction MemberDecorate(Instruction structureType, LiteralInteger member, Decoration decoration, params ReadOnlySpan<IOperand> parameters)
        {
            Instruction i = New(Op.OpMemberDecorate);
            i.AddOperand(structureType);
            i.AddOperand(member);
            i.AddOperand(decoration);
            i.AddOperand(parameters);
            return Annotation(i);
        }

        // ---- functions, variables, blocks ----

        // gets an id now; placed by AddFunction
        public Instruction Function(Instruction resultType, FunctionControlMask functionControl, Instruction functionType)
        {
            Instruction i = Result(Op.OpFunction, resultType);
            i.AddOperand(functionControl);
            i.AddOperand(functionType);
            return i;
        }

        public Instruction FunctionParameter(Instruction resultType) => Emit(Result(Op.OpFunctionParameter, resultType));
        public Instruction FunctionEnd() => V(Op.OpFunctionEnd);

        public Instruction FunctionCall(Instruction resultType, Instruction function, params ReadOnlySpan<Instruction> arguments)
        {
            Instruction i = Result(Op.OpFunctionCall, resultType);
            i.AddOperand(function);
            i.AddOperand(arguments);
            return Emit(i);
        }

        // takes an id it does not keep: AddLocalVariable / AddGlobalVariable give the variable its id
        public Instruction Variable(Instruction resultType, StorageClass storageClass, Instruction initializer = null)
        {
            Instruction i = Result(Op.OpVariable, resultType);
            i.AddOperand(storageClass);
            if (initializer != null) i.AddOperand(initializer);
            return i;
        }

        public Instruction Label() => New(Op.OpLabel);   // id and place: AddLabel

        public Instruction Branch(Instruction targetLabel) => V(Op.OpBranch, targetLabel);

        public Instruction BranchConditional(Instruction condition, Instruction trueLabel, Instruction falseLabel, params ReadOnlySpan<LiteralInteger> branchWeights)
        {
            Instruction i = New(Op.OpBranchConditional);
            i.AddOperand(condition);
            i.AddOperand(trueLabel);
            i.AddOperand(falseLabel);
            i.AddOperand(branchWeights);
            return Emit(i);
        }

        public Instruction SelectionMerge(Instruction mergeBlock, SelectionControlMask selectionControl)
        {
            Instruction i = New(Op.OpSelectionMerge);
            i.AddOperand(mergeBlock);
            i.AddOperand(selectionControl);
            return Emit(i);
        }

        public Instruction LoopMerge(Instruction mergeBlock, Instruction continueTarget, LoopControlMask loopControl)
        {
            Instruction i = New(Op.OpLoopMerge);
            i.AddOperand(mergeBlock);
            i.AddOperand(continueTarget);
            i.AddOperand(loopControl);
            return Emit(i);
        }

        public Instruction Return() => V(Op.OpReturn);
        public Instruction ReturnValue(Instruction value) => V(Op.OpReturnValue, value);
        public Instruction Kill() => V(Op.OpKill);
        public Instruction EmitVertex() => V(Op.OpEmitVertex);
        public Instruction EndPrimitive() => V(Op.OpEndPrimitive);
        public Instruction BeginInvocationInterlockEXT() => V(Op.OpBeginInvocationInterlockEXT);
        public Instruction EndInvocationInterlockEXT() => V(Op.OpEndInvocationInterlockEXT);
        public Instruction ControlBarrier(Instruction execution, Instruction memory, Instruction semantics) => V(Op.OpControlBarrier, execution, memory, semantics);
        public Instruction MemoryBarrier(Instruction memory, Instruction semantics) => V(Op.OpMemoryBarrier, memory, semantics);

        // ---- memory ----

        public Instruction Load(Instruction resultType, Instruction pointer, MemoryAccessMask memoryAccess = (MemoryAccessMask)Absent)
        {
            Instruction i = Result(Op.OpLoad, resultType);
            i.AddOperand(pointer);
            if (memoryAccess != (MemoryAccessMask)Absent) i.AddOperand(memoryAccess);
            return Emit(i);
        }

        public Instruction Store(Instruction pointer, Instruction value, MemoryAccessMask memoryAccess = (MemoryAccessMask)Absent)
        {
            Instruction i = New(Op.OpStore);
            i.AddOperand(pointer);
            i.AddOperand(value);
            if (memoryAccess != (MemoryAccessMask)Absent) i.AddOperand(memoryAccess);
            return Emit(i);
        }

        public Instruction AccessChain(Instruction resultType, Instruction baseObj, Instruction index) => R(Op.OpAccessChain, resultType, baseObj, index);
        public Instruction AccessChain(Instruction resultType, Instruction baseObj, Instruction index0, Instruction index1) =>
            R(Op.OpAccessChain, resultType, baseObj, index0, index1);
        public Instruction AccessChain(Instruction resultType, Instruction baseObj, Instruction index0, Instruction index1, Instruction index2) =>
            R(Op.OpAccessChain, resultType, baseObj, index0, index1, index2);

        public Instruction AccessChain(Instruction resultType, Instruction baseObj, params ReadOnlySpan<Instruction> indexes)
        {
            Instruction i = Result(Op.OpAccessChain, resultType);
            i.AddOperand(baseObj);
            i.AddOperand(indexes);
            return Emit(i);
        }

        // ---- composites ----

        public Instruction CompositeConstruct(Instruction resultType, params ReadOnlySpan<Instruction> constituents)
        {
            Instruction i = Result(Op.OpCompositeConstruct, resultType);
            i.AddOperand(constituents);
            return Emit(i);
        }

        public Instruction CompositeExtract(Instruction resultType, Instruction composite, params ReadOnlySpan<LiteralInteger> indexes)
        {
            Instruction i = Result(Op.OpCompositeExtract, resultType);
            i.AddOperand(composite);
            i.AddOperand(indexes);
            return Emit(i);
        }

        public Instruction VectorExtractDynamic(Instruction resultType, Instruction vector, Instruction index) => R(Op.OpVectorExtractDynamic, resultType, vector, index);

        public Instruction VectorShuffle(Instruction resultType, Instruction vector1, Instruction vector2, params ReadOnlySpan<LiteralInteger> components)
        {
            Instruction i = Result(Op.OpVectorShuffle, resultType);
            i.AddOperand(vector1);
            i.AddOperand(vector2);
            i.AddOperand(components);
            return Emit(i);
        }

        public Instruction Select(Instruction resultType, Instruction condition, Instruction object1, Instruction object2) =>
            R(Op.OpSelect, resultType, condition, object1, object2);

        // ---- conversions ----

        public Instruction Bitcast(Instruction resultType, Instruction operand) => R(Op.OpBitcast, resultType, operand);
        public Instruction ConvertFToS(Instruction resultType, Instruction value) => R(Op.OpConvertFToS, resultType, value);
        public Instruction ConvertFToU(Instruction resultType, Instruction value) => R(Op.OpConvertFToU, resultType, value);
        public Instruction ConvertSToF(Instruction resultType, Instruction value) => R(Op.OpConvertSToF, resultType, value);
        public Instruction ConvertUToF(Instruction resultType, Instruction value) => R(Op.OpConvertUToF, resultType, value);
        public Instruction FConvert(Instruction resultType, Instruction value) => R(Op.OpFConvert, resultType, value);

        // ---- arithmetic, bits, comparisons ----

        public Instruction FAdd(Instruction t, Instruction a, Instruction b) => R(Op.OpFAdd, t, a, b);
        public Instruction FSub(Instruction t, Instruction a, Instruction b) => R(Op.OpFSub, t, a, b);
        public Instruction FMul(Instruction t, Instruction a, Instruction b) => R(Op.OpFMul, t, a, b);
        public Instruction FDiv(Instruction t, Instruction a, Instruction b) => R(Op.OpFDiv, t, a, b);
        public Instruction FMod(Instruction t, Instruction a, Instruction b) => R(Op.OpFMod, t, a, b);
        public Instruction FNegate(Instruction t, Instruction a) => R(Op.OpFNegate, t, a);
        public Instruction IAdd(Instruction t, Instruction a, Instruction b) => R(Op.OpIAdd, t, a, b);
        public Instruction ISub(Instruction t, Instruction a, Instruction b) => R(Op.OpISub, t, a, b);
        public Instruction IMul(Instruction t, Instruction a, Instruction b) => R(Op.OpIMul, t, a, b);
        public Instruction SDiv(Instruction t, Instruction a, Instruction b) => R(Op.OpSDiv, t, a, b);
        public Instruction SNegate(Instruction t, Instruction a) => R(Op.OpSNegate, t, a);
        public Instruction SMulExtended(Instruction t, Instruction a, Instruction b) => R(Op.OpSMulExtended, t, a, b);
        public Instruction UMulExtended(Instruction t, Instruction a, Instruction b) => R(Op.OpUMulExtended, t, a, b);

        public Instruction BitwiseAnd(Instruction t, Instruction a, Instruction b) => R(Op.OpBitwiseAnd, t, a, b);
        public Instruction BitwiseOr(Instruction t, Instruction a, Instruction b) => R(Op.OpBitwiseOr, t, a, b);
        public Instruction BitwiseXor(Instruction t, Instruction a, Instruction b) => R(Op.OpBitwiseXor, t, a, b);
        public Instruction Not(Instruction t, Instruction a) => R(Op.OpNot, t, a);
        public Instruction ShiftLeftLogical(Instruction t, Instruction a, Instruction shift) => R(Op.OpShiftLeftLogical, t, a, shift);
        public Instruction ShiftRightLogical(Instruction t, Instruction a, Instruction shift) => R(Op.OpShiftRightLogical, t, a, shift);
        public Instruction ShiftRightArithmetic(Instruction t, Instruction a, Instruction shift) => R(Op.OpShiftRightArithmetic, t, a, shift);
        public Instruction BitCount(Instruction t, Instruction a) => R(Op.OpBitCount, t, a);
        public Instruction BitReverse(Instruction t, Instruction a) => R(Op.OpBitReverse, t, a);
        public Instruction BitFieldInsert(Instruction t, Instruction b, Instruction insert, Instruction offset, Instruction count) =>
            R(Op.OpBitFieldInsert, t, b, insert, offset, count);
        public Instruction BitFieldSExtract(Instruction t, Instruction b, Instruction offset, Instruction count) => R(Op.OpBitFieldSExtract, t, b, offset, count);
        public Instruction BitFieldUExtract(Instruction t, Instruction b, Instruction offset, Instruction count) => R(Op.OpBitFieldUExtract, t, b, offset, count);

        public Instruction LogicalAnd(Instruction t, Instruction a, Instruction b) => R(Op.OpLogicalAnd, t, a, b);
        public Instruction LogicalOr(Instruction t, Instruction a, Instruction b) => R(Op.OpLogicalOr, t, a, b);
        public Instruction LogicalNot(Instruction t, Instruction a) => R(Op.OpLogicalNot, t, a);
        public Instruction LogicalNotEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpLogicalNotEqual, t, a, b);
        public Instruction IEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpIEqual, t, a, b);
        public Instruction INotEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpINotEqual, t, a, b);
        public Instruction SGreaterThan(Instruction t, Instruction a, Instruction b) => R(Op.OpSGreaterThan, t, a, b);
        public Instruction SGreaterThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpSGreaterThanEqual, t, a, b);
        public Instruction SLessThan(Instruction t, Instruction a, Instruction b) => R(Op.OpSLessThan, t, a, b);
        public Instruction SLessThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpSLessThanEqual, t, a, b);
        public Instruction UGreaterThan(Instruction t, Instruction a, Instruction b) => R(Op.OpUGreaterThan, t, a, b);
        public Instruction UGreaterThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpUGreaterThanEqual, t, a, b);
        public Instruction ULessThan(Instruction t, Instruction a, Instruction b) => R(Op.OpULessThan, t, a, b);
        public Instruction ULessThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpULessThanEqual, t, a, b);
        public Instruction FOrdEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdEqual, t, a, b);
        public Instruction FOrdNotEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdNotEqual, t, a, b);
        public Instruction FOrdLessThan(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdLessThan, t, a, b);
        public Instruction FOrdLessThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdLessThanEqual, t, a, b);
        public Instruction FOrdGreaterThan(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdGreaterThan, t, a, b);
        public Instruction FOrdGreaterThanEqual(Instruction t, Instruction a, Instruction b) => R(Op.OpFOrdGreaterThanEqual, t, a, b);
        public Instruction IsNan(Instruction t, Instruction a) => R(Op.OpIsNan, t, a);

        public Instruction DPdx(Instruction t, Instruction p) => R(Op.OpDPdx, t, p);
        public Instruction DPdy(Instruction t, Instruction p) => R(Op.OpDPdy, t, p);

        // ---- atomics ----

        public Instruction AtomicIAdd(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicIAdd, t, p, mem, sem, v);
        public Instruction AtomicAnd(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicAnd, t, p, mem, sem, v);
        public Instruction AtomicOr(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicOr, t, p, mem, sem, v);
        public Instruction AtomicXor(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicXor, t, p, mem, sem, v);
        public Instruction AtomicSMax(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicSMax, t, p, mem, sem, v);
        public Instruction AtomicSMin(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicSMin, t, p, mem, sem, v);
        public Instruction AtomicUMax(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicUMax, t, p, mem, sem, v);
        public Instruction AtomicUMin(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicUMin, t, p, mem, sem, v);
        public Instruction AtomicExchange(Instruction t, Instruction p, Instruction mem, Instruction sem, Instruction v) => R(Op.OpAtomicExchange, t, p, mem, sem, v);
        public Instruction AtomicIIncrement(Instruction t, Instruction p, Instruction mem, Instruction sem) => R(Op.OpAtomicIIncrement, t, p, mem, sem);
        public Instruction AtomicIDecrement(Instruction t, Instruction p, Instruction mem, Instruction sem) => R(Op.OpAtomicIDecrement, t, p, mem, sem);

        public Instruction AtomicCompareExchange(Instruction t, Instruction p, Instruction mem, Instruction equal, Instruction unequal, Instruction value,
                                                 Instruction comparator)
        {
            Instruction i = Result(Op.OpAtomicCompareExchange, t);
            i.AddOperand(p);
            i.AddOperand(mem);
            i.AddOperand(equal);
            i.AddOperand(unequal);
            i.AddOperand(value);
            i.AddOperand(comparator);
            return Emit(i);
        }

        // ---- subgroup ----

        public Instruction GroupNonUniformAll(Instruction t, Instruction execution, Instruction predicate) => R(Op.OpGroupNonUniformAll, t, execution, predicate);
        public Instruction GroupNonUniformAny(Instruction t, Instruction execution, Instruction predicate) => R(Op.OpGroupNonUniformAny, t, execution, predicate);
        public Instruction GroupNonUniformAllEqual(Instruction t, Instruction execution, Instruction value) => R(Op.OpGroupNonUniformAllEqual, t, execution, value);
        public Instruction GroupNonUniformBallot(Instruction t, Instruction execution, Instruction predicate) => R(Op.OpGroupNonUniformBallot, t, execution, predicate);
        public Instruction GroupNonUniformShuffle(Instruction t, Instruction execution, Instruction value, Instruction id) =>
            R(Op.OpGroupNonUniformShuffle, t, execution, value, id);
        public Instruction GroupNonUniformShuffleXor(Instruction t, Instruction execution, Instruction value, Instruction mask) =>
            R(Op.OpGroupNonUniformShuffleXor, t, execution, value, mask);
        public Instruction GroupNonUniformShuffleUp(Instruction t, Instruction execution, Instruction value, Instruction delta) =>
            R(Op.OpGroupNonUniformShuffleUp, t, execution, value, delta);
        public Instruction GroupNonUniformShuffleDown(Instruction t, Instruction execution, Instruction value, Instruction delta) =>
            R(Op.OpGroupNonUniformShuffleDown, t, execution, value, delta);

        // ---- images ----

        public Instruction SampledImage(Instruction t, Instruction image, Instruction sampler) => R(Op.OpSampledImage, t, image, sampler);
        public Instruction Image(Instruction t, Instruction sampledImage) => R(Op.OpImage, t, sampledImage);
        public Instruction ImageQuerySize(Instruction t, Instruction image) => R(Op.OpImageQuerySize, t, image);
        public Instruction ImageQuerySizeLod(Instruction t, Instruction image, Instruction lod) => R(Op.OpImageQuerySizeLod, t, image, lod);
        public Instruction ImageQueryLevels(Instruction t, Instruction image) => R(Op.OpImageQueryLevels, t, image);
        public Instruction ImageQuerySamples(Instruction t, Instruction image) => R(Op.OpImageQuerySamples, t, image);
        public Instruction ImageQueryLod(Instruction t, Instruction sampledImage, Instruction coordinate) => R(Op.OpImageQueryLod, t, sampledImage, coordinate);
        public Instruction ImageTexelPointer(Instruction t, Instruction image, Instruction coordinate, Instruction sample) =>
            R(Op.OpImageTexelPointer, t, image, coordinate, sample);

        public Instruction ImageSampleImplicitLod(Instruction t, Instruction sampledImage, Instruction coordinate, ImageOperandsMask mask, params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageSampleImplicitLod, t, [sampledImage, coordinate], mask, false, ids);
        public Instruction ImageSampleExplicitLod(Instruction t, Instruction sampledImage, Instruction coordinate, ImageOperandsMask mask, params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageSampleExplicitLod, t, [sampledImage, coordinate], mask, true, ids);
        public Instruction ImageSampleDrefImplicitLod(Instruction t, Instruction sampledImage, Instruction coordinate, Instruction dref, ImageOperandsMask mask,
                                                      params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageSampleDrefImplicitLod, t, [sampledImage, coordinate, dref], mask, false, ids);
        public Instruction ImageSampleDrefExplicitLod(Instruction t, Instruction sampledImage, Instruction coordinate, Instruction dref, ImageOperandsMask mask,
                                                      params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageSampleDrefExplicitLod, t, [sampledImage, coordinate, dref], mask, true, ids);
        public Instruction ImageFetch(Instruction t, Instruction image, Instruction coordinate, ImageOperandsMask mask, params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageFetch, t, [image, coordinate], mask, false, ids);
        public Instruction ImageGather(Instruction t, Instruction sampledImage, Instruction coordinate, Instruction component, ImageOperandsMask mask,
                                       params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageGather, t, [sampledImage, coordinate, component], mask, false, ids);
        public Instruction ImageDrefGather(Instruction t, Instruction sampledImage, Instruction coordinate, Instruction dref, ImageOperandsMask mask,
                                           params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageDrefGather, t, [sampledImage, coordinate, dref], mask, false, ids);
        public Instruction ImageRead(Instruction t, Instruction image, Instruction coordinate, ImageOperandsMask mask, params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageRead, t, [image, coordinate], mask, false, ids);
        public Instruction ImageWrite(Instruction image, Instruction coordinate, Instruction texel, ImageOperandsMask mask, params ReadOnlySpan<Instruction> ids) =>
            ImageOp(Op.OpImageWrite, null, [image, coordinate, texel], mask, false, ids);

        // ---- GLSL.std.450 (numbers from the GLSL.std.450 specification) ----

        public Instruction GlslRoundEven(Instruction t, Instruction x) => Glsl(2, t, x);
        public Instruction GlslTrunc(Instruction t, Instruction x) => Glsl(3, t, x);
        public Instruction GlslFAbs(Instruction t, Instruction x) => Glsl(4, t, x);
        public Instruction GlslSAbs(Instruction t, Instruction x) => Glsl(5, t, x);
        public Instruction GlslFloor(Instruction t, Instruction x) => Glsl(8, t, x);
        public Instruction GlslCeil(Instruction t, Instruction x) => Glsl(9, t, x);
        public Instruction GlslSin(Instruction t, Instruction x) => Glsl(13, t, x);
        public Instruction GlslCos(Instruction t, Instruction x) => Glsl(14, t, x);
        public Instruction GlslExp2(Instruction t, Instruction x) => Glsl(29, t, x);
        public Instruction GlslLog2(Instruction t, Instruction x) => Glsl(30, t, x);
        public Instruction GlslSqrt(Instruction t, Instruction x) => Glsl(31, t, x);
        public Instruction GlslInverseSqrt(Instruction t, Instruction x) => Glsl(32, t, x);
        public Instruction GlslFMin(Instruction t, Instruction x, Instruction y) => Glsl(37, t, x, y);
        public Instruction GlslUMin(Instruction t, Instruction x, Instruction y) => Glsl(38, t, x, y);
        public Instruction GlslSMin(Instruction t, Instruction x, Instruction y) => Glsl(39, t, x, y);
        public Instruction GlslFMax(Instruction t, Instruction x, Instruction y) => Glsl(40, t, x, y);
        public Instruction GlslUMax(Instruction t, Instruction x, Instruction y) => Glsl(41, t, x, y);
        public Instruction GlslSMax(Instruction t, Instruction x, Instruction y) => Glsl(42, t, x, y);
        public Instruction GlslFClamp(Instruction t, Instruction x, Instruction lo, Instruction hi) => Glsl(43, t, x, lo, hi);
        public Instruction GlslUClamp(Instruction t, Instruction x, Instruction lo, Instruction hi) => Glsl(44, t, x, lo, hi);
        public Instruction GlslSClamp(Instruction t, Instruction x, Instruction lo, Instruction hi) => Glsl(45, t, x, lo, hi);
        public Instruction GlslFma(Instruction t, Instruction a, Instruction b, Instruction c) => Glsl(50, t, a, b, c);
        public Instruction GlslPackHalf2x16(Instruction t, Instruction v) => Glsl(58, t, v);
        public Instruction GlslPackDouble2x32(Instruction t, Instruction v) => Glsl(59, t, v);
        public Instruction GlslUnpackHalf2x16(Instruction t, Instruction v) => Glsl(62, t, v);
        public Instruction GlslUnpackDouble2x32(Instruction t, Instruction v) => Glsl(65, t, v);
        public Instruction GlslFindILsb(Instruction t, Instruction v) => Glsl(73, t, v);
        public Instruction GlslFindSMsb(Instruction t, Instruction v) => Glsl(74, t, v);
        public Instruction GlslFindUMsb(Instruction t, Instruction v) => Glsl(75, t, v);
        public Instruction GlslNMin(Instruction t, Instruction x, Instruction y) => Glsl(79, t, x, y);
        public Instruction GlslNMax(Instruction t, Instruction x, Instruction y) => Glsl(80, t, x, y);
        public Instruction GlslNClamp(Instruction t, Instruction x, Instruction lo, Instruction hi) => Glsl(81, t, x, lo, hi);
    }
}
