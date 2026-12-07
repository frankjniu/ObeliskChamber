// Recognizes the fragment shader interlock (FSI) helper functions NVIDIA's compiler emits as called functions in Maxwell code,
// so the translator can replace them with built-ins. On the decoded program, before translation:
// - a function matching one of the two known "get address" helpers (the lock word's address from the affinity and ordering
//   ticket special registers, the ticket's high half and the increment), with a plausible register allocation, becomes
//   Unused, and its result registers are remembered;
// - then, if one was found, a function that first calls an "is last warp thread" helper and then matches the begin pattern
//   (spin until the lock word's high half equals the ticket) becomes BuiltInFSIBegin, or the end pattern (add the increment
//   to the lock word) BuiltInFSIEnd; it stops being a caller of the helper it calls.
//
// Matching compares a function's dataflow tree with a pattern tree: the function's instructions in order, each pointing to
// the instructions that define its predicate and register sources; an instruction whose result is used becomes part of its
// user's tree, the rest (and a label for each block with several predecessors) are the roots, in order. Sources not defined
// in the function are registers passed in, compared against the remembered registers.
//
// Derived from Ryujinx's Translation/FunctionMatch (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results:
// the same patterns, matched in the same order with the same side effects (debug tree printers left out).

using Ryujinx.Graphics.Shader.Decoders;
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;

namespace Nx.Shaders.Passes
{
    static class FunctionMatch
    {
        private static readonly IPattern[] GetAddressPattern = Patterns.FsiGetAddress();
        private static readonly IPattern[] GetAddressV2Pattern = Patterns.FsiGetAddressV2();
        private static readonly IPattern[] IsLastWarpThreadPattern = Patterns.FsiIsLastWarpThread();
        private static readonly IPattern[] BeginPattern = Patterns.FsiBegin();
        private static readonly IPattern[] EndPattern = Patterns.FsiEnd();

        // Registers passed into the FSI functions, by call argument number (CallArg in the patterns): 0 the predicate the "is
        // last warp thread" helper sets, 1 the lock word address (low), 2 the increment, 3 the expected ticket.
        private const int ArgIsLastThread = 0;
        private const int ArgAddressLow = 1;
        private const int ArgIncrement = 2;
        private const int ArgTicket = 3;

        public static void RunPass(DecodedProgram program)
        {
            byte[] callArgs = new byte[4];

            if (!FindGetAddress(program, callArgs))
            {
                return;
            }

            foreach (DecodedFunction function in program)
            {
                if (function.IsCompilerGenerated || function == program.MainFunction)
                {
                    continue;
                }

                Node[] tree = BuildTree(function.Blocks);

                if (MatchesFsi(BeginPattern, program, function, tree, callArgs))
                {
                    function.Type = FunctionType.BuiltInFSIBegin;
                }
                else if (MatchesFsi(EndPattern, program, function, tree, callArgs))
                {
                    function.Type = FunctionType.BuiltInFSIEnd;
                }
            }
        }

        // The first function (other than main) that matches a get-address pattern with a plausible allocation: distinct
        // result registers, none RZ, the address high word in the register after the low one (and the other two not there).
        private static bool FindGetAddress(DecodedProgram program, byte[] callArgs)
        {
            foreach (DecodedFunction function in program)
            {
                if (function == program.MainFunction)
                {
                    continue;
                }

                int addressHigh = 0;

                Node[] tree = BuildTree(function.Blocks);

                // The two variants order their result instructions differently.
                if (Matches(GetAddressPattern, tree))
                {
                    callArgs[ArgAddressLow] = tree[0].Rd;
                    callArgs[ArgIncrement] = tree[2].Rd;
                    callArgs[ArgTicket] = tree[1].Rd;
                    addressHigh = tree[3].Rd;
                }
                else if (Matches(GetAddressV2Pattern, tree))
                {
                    callArgs[ArgAddressLow] = tree[2].Rd;
                    callArgs[ArgIncrement] = tree[1].Rd;
                    callArgs[ArgTicket] = tree[0].Rd;
                    addressHigh = tree[3].Rd;
                }

                // (When this function matched neither, addressHigh is 0 and the check fails, whatever callArgs holds.)
                int low = callArgs[ArgAddressLow];
                int increment = callArgs[ArgIncrement];
                int ticket = callArgs[ArgTicket];

                if (low != increment &&
                    increment != ticket &&
                    low != ticket &&
                    low + 1 != increment &&
                    low + 1 != ticket &&
                    low + 1 == addressHigh &&
                    increment != RegisterConsts.RegisterZeroIndex &&
                    ticket != RegisterConsts.RegisterZeroIndex &&
                    addressHigh != RegisterConsts.RegisterZeroIndex)
                {
                    function.Type = FunctionType.Unused;
                    return true;
                }
            }

            return false;
        }

        // The function's first block ends in a call to a function matching the "is last warp thread" helper, and the function
        // matches the pattern given that helper's predicate.
        private static bool MatchesFsi(IPattern[] pattern, DecodedProgram program, DecodedFunction function, Node[] tree, byte[] callArgs)
        {
            if (function.Blocks.Length == 0)
            {
                return false;
            }

            InstOp call = function.Blocks[0].GetLastOp();

            if (call.Name != InstName.Cal)
            {
                return false;
            }

            DecodedFunction callee = program.GetFunctionByAddress(call.GetAbsoluteAddress());

            if (callee == null)
            {
                return false;
            }

            Node[] calleeTree = BuildTree(callee.Blocks);

            if (!Matches(IsLastWarpThreadPattern, calleeTree))
            {
                return false;
            }

            callArgs[ArgIsLastThread] = calleeTree[0].Pd;

            if (!Matches(pattern, tree, callArgs))
            {
                return false;
            }

            callee.RemoveCaller(function);

            return true;
        }

        // ---- the function's tree ----

        // An edge from a use to what it reads: the defining node and which of its results (0 first), or no node and
        // -1 (RZ or PT) or -(register + 2) (a register or predicate not defined in the function so far). Inverted: a negated
        // predicate.
        private readonly record struct Use(int Index, bool Inverted, Node Node)
        {
            public Use(int index, Node node) : this(index, false, node)
            {
            }

            public Use Flipped => this with { Inverted = !Inverted };
        }

        // An instruction, or a label (the start of a block with several predecessors). Order: the number of labels before an
        // instruction that depends on memory order (loads, atomics), else 0; a label's own number.
        private sealed class Node
        {
            public readonly InstOp Op;
            public readonly List<Use> Uses;
            public readonly bool IsLabel;
            public readonly byte Order;

            public Node(byte order)
            {
                IsLabel = true;
                Order = order;
            }

            public Node(InstOp op, byte order)
            {
                Op = op;
                Uses = [];
                Order = order;
            }

            public byte Pd => (byte)((Op.RawOpCode >> 3) & 7);

            public byte Rd => (byte)Op.RawOpCode;
        }

        private static Node[] BuildTree(Block[] blocks)
        {
            List<Node> roots = [];
            Dictionary<ulong, Node> labels = new();

            Use[] predDefs = new Use[RegisterConsts.PredsCount];
            Use[] gprDefs = new Use[RegisterConsts.GprsCount];

            // A use of a defined value takes its node out of the roots (it is now part of this tree).
            Use UsePred(byte index, bool inverted)
            {
                if (index == RegisterConsts.PredicateTrueIndex)
                {
                    return new Use(-1, null);
                }

                Use use = Consume(predDefs[index], index);

                return inverted ? use.Flipped : use;
            }

            Use UseGpr(byte index)
            {
                return index == RegisterConsts.RegisterZeroIndex ? new Use(-1, null) : Consume(gprDefs[index], index);
            }

            Use Consume(Use def, int index)
            {
                if (def.Node == null)
                {
                    return new Use(-(index + 2), null);
                }

                roots.Remove(def.Node);

                return def;
            }

            byte order = 0;

            foreach (Block block in blocks)
            {
                if (block.Predecessors.Count > 1)
                {
                    Node label = new(order++);
                    roots.Add(label);
                    labels.Add(block.Address, label);
                }

                foreach (InstOp op in block.OpCodes)
                {
                    Node node = new(op, DependsOnMemoryOrder(op.Name) ? order : (byte)0);
                    ulong raw = op.RawOpCode;

                    // Sources, in a fixed order: guard predicate, predicate source, Ra, Rb, Rc, branch target label.
                    if (!op.Props.HasFlag(InstProps.NoPred))
                    {
                        node.Uses.Add(UsePred((byte)((raw >> 16) & 7), (raw & 0x80000) != 0));
                    }

                    if (op.Props.HasFlag(InstProps.Ps))
                    {
                        node.Uses.Add(UsePred((byte)((raw >> 39) & 7), (raw & 0x40000000000) != 0));
                    }

                    if (op.Props.HasFlag(InstProps.Ra))
                    {
                        node.Uses.Add(UseGpr((byte)(raw >> 8)));
                    }

                    if ((op.Props & (InstProps.Rb | InstProps.Rb2)) != 0)
                    {
                        node.Uses.Add(UseGpr(op.Props.HasFlag(InstProps.Rb2) ? (byte)raw : (byte)(raw >> 20)));
                    }

                    if (op.Props.HasFlag(InstProps.Rc))
                    {
                        node.Uses.Add(UseGpr((byte)(raw >> 39)));
                    }

                    if (op.Name == InstName.Bra && labels.TryGetValue(op.GetAbsoluteAddress(), out Node target))
                    {
                        node.Uses.Add(new Use(0, target));
                    }

                    // Results: the predicate destination (if any) is result 0, then Rd. RZ and PT are not recorded.
                    int result = 0;
                    InstProps pdKind = op.Props & InstProps.PdMask;

                    if (pdKind != 0)
                    {
                        int shift = pdKind switch
                        {
                            InstProps.Pd => 3,
                            InstProps.LPd => 48,
                            InstProps.SPd => 30,
                            InstProps.TPd => 51,
                            InstProps.VPd => 45,
                            _ => throw new InvalidOperationException($"Table has unknown predicate destination {pdKind}."),
                        };

                        byte pd = (byte)((raw >> shift) & 7);

                        if (pd != RegisterConsts.PredicateTrueIndex)
                        {
                            predDefs[pd] = new Use(result, node);
                        }

                        result++;
                    }

                    if (op.Props.HasFlag(InstProps.Rd))
                    {
                        byte rd = (byte)raw;

                        if (rd != RegisterConsts.RegisterZeroIndex)
                        {
                            gprDefs[rd] = new Use(result, node);
                        }
                    }

                    roots.Add(node);
                }
            }

            return roots.ToArray();
        }

        private static bool DependsOnMemoryOrder(InstName name)
        {
            return name is
                InstName.Atom or InstName.AtomCas or InstName.Atoms or InstName.AtomsCas or
                InstName.Ld or InstName.Ldg or InstName.Ldl or InstName.Lds or
                InstName.Suatom or InstName.SuatomB or InstName.SuatomB2 or InstName.SuatomCas or InstName.SuatomCasB or
                InstName.Suld or InstName.SuldB or InstName.SuldD or InstName.SuldDB;
        }

        // ---- matching ----

        private static bool Matches(IPattern[] pattern, Node[] tree, byte[] callArgs = null)
        {
            if (pattern.Length != tree.Length)
            {
                return false;
            }

            for (int i = 0; i < pattern.Length; i++)
            {
                if (!Matches(pattern[i], tree[i], callArgs))
                {
                    return false;
                }
            }

            return true;
        }

        private static bool Matches(IPattern pattern, Node node, byte[] callArgs)
        {
            // A label node has a default Op (name Invalid, no properties), which only the label pattern accepts.
            if (!pattern.Accepts(node.Op) ||
                pattern.IsLabel != node.IsLabel ||
                pattern.Order != node.Order ||
                pattern.IsImm != node.Op.Props.HasFlag(InstProps.Ib))
            {
                return false;
            }

            if (pattern.IsLabel)
            {
                return true;
            }

            if (pattern.Uses.Count != node.Uses.Count)
            {
                return false;
            }

            for (int i = 0; i < pattern.Uses.Count; i++)
            {
                PatternUse expected = pattern.Uses[i];
                Use actual = node.Uses[i];

                if (expected.Index <= -2)
                {
                    // A call argument: the register passed in must be the one remembered for it.
                    if (callArgs[-expected.Index - 2] != -actual.Index - 2)
                    {
                        return false;
                    }
                }
                else if (expected.Index != actual.Index)
                {
                    return false;
                }

                if (expected.Inverted != actual.Inverted || (expected.Node == null) != (actual.Node == null))
                {
                    return false;
                }

                if (expected.Node != null && !Matches(expected.Node, actual.Node, callArgs))
                {
                    return false;
                }
            }

            return true;
        }

        // ---- patterns ----

        private interface IPattern
        {
            List<PatternUse> Uses { get; }
            bool IsLabel { get; }
            byte Order { get; }
            bool IsImm { get; }

            bool Accepts(InstOp op);
        }

        // As Use, with Index -(n + 2) meaning call argument n.
        private readonly record struct PatternUse(int Index, bool Inverted, IPattern Node)
        {
            public PatternUse Inv => this with { Inverted = !Inverted };
        }

        // An instruction (or label) pattern: the instruction name and a test on its encoding, read as the instruction's
        // decoder struct T.
        private sealed class Pattern<T> : IPattern
        {
            private readonly InstName _name;
            private readonly Func<T, bool> _test;

            public List<PatternUse> Uses { get; } = [];
            public bool IsLabel { get; }
            public byte Order { get; }
            public bool IsImm { get; }

            public PatternUse Out => new(0, false, this);

            public Pattern(InstName name, Func<T, bool> test, bool isLabel = false, byte order = 0, bool isImm = false)
            {
                _name = name;
                _test = test;
                IsLabel = isLabel;
                Order = order;
                IsImm = isImm;
            }

            public Pattern<T> Use(PatternUse use)
            {
                Uses.Add(use);
                return this;
            }

            public PatternUse OutAt(int index) => new(index, false, this);

            public bool Accepts(InstOp op)
            {
                if (op.Name != _name)
                {
                    return false;
                }

                ulong raw = op.RawOpCode;

                return _test(Unsafe.As<ulong, T>(ref raw));
            }
        }

        // The pattern trees, root instructions in program order (see the header). PT and RZ both match "no register"
        // (index -1); CallArg(n) matches the register remembered for call argument n.
        private static class Patterns
        {
            public static IPattern[] FsiGetAddress()
            {
                PatternUse affinity = S2r(SReg.Affinity).Use(PT).Out;
                PatternUse ticket = S2r(SReg.OrderingTicket).Use(PT).Out;

                return
                [
                    // address low (sets the carry): constant buffer word + ((affinity & 0xff) << 8 + (ticket & 0xff)) * 4
                    Iscadd(cc: true, 2, 0, 404)
                        .Use(PT)
                        .Use(Iscadd(cc: false, 8)
                            .Use(PT)
                            .Use(Lop32i(LogicOp.And, 0xff).Use(PT).Use(affinity).Out)
                            .Use(Lop32i(LogicOp.And, 0xff).Use(PT).Use(ticket).Out).Out),
                    // expected ticket: the ticket's high half
                    ShrU32W(16).Use(PT).Use(ticket),
                    // increment: (ticket & 0xfe00) + 0x200
                    Iadd32i(0x200).Use(PT).Use(Lop32i(LogicOp.And, 0xfe00).Use(PT).Use(ticket).Out),
                    // address high: the next constant buffer word + the carry
                    Iadd(x: true, 0, 405).Use(PT).Use(RZ),
                    Ret().Use(PT),
                ];
            }

            public static IPattern[] FsiGetAddressV2()
            {
                PatternUse affinity = S2r(SReg.Affinity).Use(PT).Out;
                PatternUse ticket = S2r(SReg.OrderingTicket).Use(PT).Out;

                return
                [
                    ShrU32W(16).Use(PT).Use(ticket),
                    Iadd32i(0x200).Use(PT).Use(Lop32i(LogicOp.And, 0xfe00).Use(PT).Use(ticket).Out),
                    // as above, with BFI putting the affinity's low byte above the ticket's
                    Iscadd(cc: true, 2, 0, 404)
                        .Use(PT)
                        .Use(Bfi(0x808)
                            .Use(PT)
                            .Use(affinity)
                            .Use(Lop32i(LogicOp.And, 0xff).Use(PT).Use(ticket).Out).Out),
                    Iadd(x: true, 0, 405).Use(PT).Use(RZ),
                    Ret().Use(PT),
                ];
            }

            // Sets a predicate: this lane is the highest live lane of the warp.
            public static IPattern[] FsiIsLastWarpThread()
            {
                PatternUse threadKill = S2r(SReg.ThreadKill).Use(PT).Out;
                PatternUse laneId = S2r(SReg.LaneId).Use(PT).Out;

                return
                [
                    IsetpU32(IComp.Eq)
                        .Use(PT)
                        .Use(PT)
                        .Use(FloU32()
                            .Use(PT)
                            .Use(Vote(VoteMode.Any)
                                .Use(PT)
                                .Use(IsetpU32(IComp.Ne)
                                    .Use(PT)
                                    .Use(PT)
                                    .Use(Lop(negB: true, LogicOp.PassB)
                                        .Use(PT)
                                        .Use(RZ)
                                        .Use(threadKill).OutAt(1))
                                    .Use(RZ).Out).OutAt(1)).Out)
                        .Use(laneId),
                    Ret().Use(PT),
                ];
            }

            // Returns unless the last lane; returns if the lock word's high half is already the ticket; else spins on it.
            public static IPattern[] FsiBegin()
            {
                PatternUse addressLow = CallArg(ArgAddressLow);

                static PatternUse HighHalfIsTicket(PatternUse word)
                {
                    PatternUse ticket = CallArg(ArgTicket);

                    return IsetpU32(IComp.Eq)
                        .Use(PT)
                        .Use(PT)
                        .Use(ShrU32W(16).Use(PT).Use(word).Out)
                        .Use(ticket).Out;
                }

                Pattern<byte> loop;

                return
                [
                    Cal(),
                    Ret().Use(CallArg(ArgIsLastThread).Inv),
                    Ret().Use(HighHalfIsTicket(LdgE(CacheOpLd.Cg, LsSize.B32).Use(PT).Use(addressLow).Out)),
                    loop = Label(),
                    Bra().Use(HighHalfIsTicket(LdgE(CacheOpLd.Cg, LsSize.B32, 1).Use(PT).Use(addressLow).Out).Inv).Use(loop.Out),
                    Ret().Use(PT),
                ];
            }

            // Returns unless the last lane; after a memory barrier, returns if ThreadKill is set; else the highest lane in the
            // vote adds the increment times the number of voting lanes to the lock word.
            public static IPattern[] FsiEnd()
            {
                PatternUse vote = Vote(VoteMode.All).Use(PT).Use(PT).OutAt(1);
                PatternUse count = Popc().Use(PT).Use(vote).Out;
                PatternUse threadKill = S2r(SReg.ThreadKill).Use(PT).Out;
                PatternUse laneId = S2r(SReg.LaneId).Use(PT).Out;

                PatternUse addressLow = CallArg(ArgAddressLow);
                PatternUse increment = CallArg(ArgIncrement);

                return
                [
                    Cal(),
                    Ret().Use(CallArg(ArgIsLastThread).Inv),
                    Membar(Ryujinx.Graphics.Shader.Decoders.Membar.Vc).Use(PT),
                    Ret().Use(IsetpU32(IComp.Ne).Use(PT).Use(PT).Use(threadKill).Use(RZ).Out),
                    RedE(RedOp.Add, AtomSize.U32)
                        .Use(IsetpU32(IComp.Eq)
                            .Use(PT)
                            .Use(PT)
                            .Use(FloU32().Use(PT).Use(vote).Out)
                            .Use(laneId).Out)
                        .Use(addressLow)
                        // increment * count as three XMADs
                        .Use(Xmad(XmadCop.Cbcc, psl: true, hiloA: true, hiloB: true)
                            .Use(PT)
                            .Use(increment)
                            .Use(Xmad(XmadCop.Cfull, mrg: true, hiloB: true)
                                .Use(PT)
                                .Use(increment)
                                .Use(count)
                                .Use(RZ).Out)
                            .Use(Xmad(XmadCop.Cfull)
                                .Use(PT)
                                .Use(increment)
                                .Use(count)
                                .Use(RZ).Out).Out),
                    Ret().Use(PT),
                ];
            }

            private static Pattern<InstBfiI> Bfi(int imm) =>
                new(InstName.Bfi, op => !op.WriteCC && op.Imm20 == imm, isImm: true);

            private static Pattern<InstBra> Bra() =>
                new(InstName.Bra, op => op.Ccc == Ccc.T && !op.Ca);

            private static Pattern<InstCal> Cal() =>
                new(InstName.Cal, op => !op.Ca && op.Inc);

            private static Pattern<InstFloR> FloU32() =>
                new(InstName.Flo, op => !op.Signed && !op.Sh && !op.NegB && !op.WriteCC);

            private static Pattern<InstIaddC> Iadd(bool x, int cbufSlot, int cbufOffset) =>
                new(InstName.Iadd, op =>
                    !op.Sat && !op.WriteCC && op.X == x && op.AvgMode == AvgMode.NoNeg &&
                    op.CbufSlot == cbufSlot && op.CbufOffset == cbufOffset);

            private static Pattern<InstIadd32i> Iadd32i(int imm) =>
                new(InstName.Iadd32i, op => !op.Sat && !op.WriteCC && !op.X && op.AvgMode == AvgMode.NoNeg && op.Imm32 == imm);

            private static Pattern<InstIscaddR> Iscadd(bool cc, int imm) =>
                new(InstName.Iscadd, op => op.WriteCC == cc && op.AvgMode == AvgMode.NoNeg && op.Imm5 == imm);

            private static Pattern<InstIscaddC> Iscadd(bool cc, int imm, int cbufSlot, int cbufOffset) =>
                new(InstName.Iscadd, op =>
                    op.WriteCC == cc && op.AvgMode == AvgMode.NoNeg && op.Imm5 == imm &&
                    op.CbufSlot == cbufSlot && op.CbufOffset == cbufOffset);

            private static Pattern<InstIsetpR> IsetpU32(IComp comp) =>
                new(InstName.Isetp, op => !op.Signed && op.IComp == comp && op.Bop == BoolOp.And);

            private static Pattern<byte> Label() =>
                new(InstName.Invalid, op => true, isLabel: true);

            private static Pattern<InstLopR> Lop(bool negB, LogicOp logicOp) =>
                new(InstName.Lop, op => !op.NegA && op.NegB == negB && !op.WriteCC && !op.X && op.Lop == logicOp && op.PredicateOp == PredicateOp.F);

            private static Pattern<InstLop32i> Lop32i(LogicOp logicOp, int imm) =>
                new(InstName.Lop32i, op => !op.NegA && !op.NegB && !op.X && !op.WriteCC && op.LogicOp == logicOp && op.Imm32 == imm);

            private static Pattern<InstMembar> Membar(Membar membar) =>
                new(InstName.Membar, op => op.Membar == membar);

            private static Pattern<InstPopcR> Popc() =>
                new(InstName.Popc, op => !op.NegB);

            private static Pattern<InstRet> Ret() =>
                new(InstName.Ret, op => op.Ccc == Ccc.T);

            private static Pattern<InstS2r> S2r(SReg reg) =>
                new(InstName.S2r, op => op.SReg == reg);

            private static Pattern<InstShrI> ShrU32W(int imm) =>
                new(InstName.Shr, op => !op.Signed && !op.Brev && op.M && op.XMode == 0 && op.Imm20 == imm, isImm: true);

            private static Pattern<InstLdg> LdgE(CacheOpLd cacheOp, LsSize size, byte order = 0) =>
                new(InstName.Ldg, op => op.E && op.CacheOp == cacheOp && op.LsSize == size, order: order);

            private static Pattern<InstRed> RedE(RedOp redOp, AtomSize size, byte order = 0) =>
                new(InstName.Red, op => op.E && op.RedOp == redOp && op.RedSize == size, order: order);

            private static Pattern<InstVote> Vote(VoteMode mode) =>
                new(InstName.Vote, op => op.VoteMode == mode);

            private static Pattern<InstXmadR> Xmad(XmadCop cop, bool psl = false, bool mrg = false, bool hiloA = false, bool hiloB = false) =>
                new(InstName.Xmad, op => op.XmadCop == cop && op.Psl == psl && op.Mrg == mrg && op.HiloA == hiloA && op.HiloB == hiloB);

            private static PatternUse PT => new(-1, false, null);

            private static PatternUse RZ => new(-1, false, null);

            private static PatternUse CallArg(int index) => new(-(index + 2), false, null);
        }
    }
}
