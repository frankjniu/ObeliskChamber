// SPDX-License-Identifier: MIT
// --self-tests program ei.emitter_insts: calls every EmitterContextInsts helper (translate/EmitterInsts.cs; each overload, each bool and
// FP32/FP64 choice) on a bare emitter context through reflection and lists the operations it adds, so a helper no program reaches
// is still checked.
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Text;

namespace SpirvHarness
{
    static partial class SelfTests
    {
        static string EmitterHelperDump()
        {
            Assembly asm = typeof(TranslatorContext).Assembly;
            Type insts = asm.GetType("Ryujinx.Graphics.Shader.Translation.EmitterContextInsts");
            Type ecType = asm.GetType("Ryujinx.Graphics.Shader.Translation.EmitterContext");
            Type opHelper = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper");
            Type operandType = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.Operand");
            Type instType = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.Instruction");
            Type skType = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.StorageKind");
            Type tfType = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.TextureFlags");
            Type ioType = asm.GetType("Ryujinx.Graphics.Shader.IntermediateRepresentation.IoVariable");
            MethodInfo constM = opHelper.GetMethod("Const", new[] { typeof(int) });
            object Const(int v) => constM.Invoke(null, new object[] { v });
            var sb = new StringBuilder();
            var methods = insts.GetMethods(BindingFlags.Public | BindingFlags.Static).OrderBy(m => m.Name).ThenBy(m => string.Join(",", m.GetParameters().Select(p => p.ParameterType.Name))).ToList();
            int calls = 0;
            foreach (MethodInfo m in methods)
            {
                var ps = m.GetParameters().Skip(1).ToArray();
                // choices: bools both ways, Instruction FP32/FP64, Operand null for the IoVariable/invocation ones too
                var choiceLists = ps.Select(p =>
                {
                    Type t = p.ParameterType;
                    if (t == typeof(bool)) return new object[] { false, true };
                    if (t == instType) return new object[] { Enum.Parse(instType, "FP32"), Enum.Parse(instType, "FP64") };
                    if (t == operandType && (p.Name == "primVertex" || p.Name == "invocationId")) return new object[] { null, "op" };
                    return new object[] { "x" };
                }).ToList();
                IEnumerable<object[]> combos = new[] { new object[0] };
                foreach (var cl in choiceLists) combos = combos.SelectMany(c => cl.Select(x => c.Append(x).ToArray()));
                foreach (var combo in combos)
                {
                    object ec = Activator.CreateInstance(ecType, nonPublic: true);
                    var ids = new Dictionary<object, int>(ReferenceEqualityComparer.Instance);
                    int next = 0;
                    string Id(object o) { if (o == null) return "null"; if (!ids.TryGetValue(o, out int i)) ids[o] = i = next++; var t = o.GetType(); return $"#{i}:{t.GetProperty("Type").GetValue(o)}:{t.GetProperty("Value").GetValue(o)}"; }
                    int cv = 100;
                    object[] args = new object[ps.Length + 1];
                    args[0] = ec;
                    for (int k = 0; k < ps.Length; k++)
                    {
                        Type t = ps[k].ParameterType;
                        object ch = combo[k];
                        object a;
                        if (t == typeof(bool) || t == instType) a = ch;
                        else if (t == operandType) a = ch == null ? null : Const(cv++);
                        else if (t == operandType.MakeArrayType()) a = new[] { Const(cv++), Const(cv++) }.Select(x => x).ToArray() is var arr ? CastArr(arr, operandType) : null;
                        else if (t == typeof(int)) a = 7 + k;
                        else if (t == typeof(double)) a = 1.25;
                        else if (t == skType) a = Enum.ToObject(skType, 3);
                        else if (t == ioType) a = Enum.ToObject(ioType, 5);
                        else if (t == typeof(SamplerType)) a = SamplerType.Texture2D | SamplerType.Array;
                        else if (t == typeof(TextureFormat)) a = TextureFormat.R16G16Float;
                        else if (t == tfType) a = Enum.ToObject(tfType, 0x5);
                        else if (t == typeof(SetBindingPair)) a = new SetBindingPair(2, 9);
                        else throw new Exception("arg type " + t);
                        args[k + 1] = a;
                        if (a != null && t == operandType) Id(a);
                        if (a is Array ar) foreach (var x in ar) Id(x);
                    }
                    sb.Append(m.Name).Append('(').Append(string.Join(",", ps.Select((p, k) => p.ParameterType.Name + "=" + (combo[k] ?? "null")))).Append(") -> ");
                    calls++;
                    try
                    {
                        object ret = m.Invoke(null, args);
                        if (ret is System.Runtime.CompilerServices.ITuple tup) sb.Append("(" + Id(tup[0]) + "," + Id(tup[1]) + ")"); else sb.Append(m.ReturnType == typeof(void) ? "void" : Id(ret));
                    }
                    catch (TargetInvocationException e) { sb.Append("EXC " + e.InnerException.GetType().Name + ": " + e.InnerException.Message); }
                    sb.Append('\n');
                    var ops = (Array)ecType.GetMethod("GetOperations").Invoke(ec, null);
                    foreach (object op in ops)
                    {
                        Type ot = op.GetType();
                        sb.Append("   ").Append(ot.Name).Append(' ').Append(ot.GetProperty("Inst").GetValue(op)).Append(" sk=").Append(ot.GetProperty("StorageKind").GetValue(op)).Append(" idx=").Append(ot.GetProperty("Index").GetValue(op));
                        int dc = (int)ot.GetProperty("DestsCount").GetValue(op);
                        for (int d = 0; d < dc; d++) sb.Append(" d=").Append(Id(ot.GetMethod("GetDest").Invoke(op, new object[] { d })));
                        int sc = (int)ot.GetProperty("SourcesCount").GetValue(op);
                        for (int s = 0; s < sc; s++) sb.Append(" s=").Append(Id(ot.GetMethod("GetSource").Invoke(op, new object[] { s })));
                        foreach (string pn in new[] { "Type", "Format", "Flags", "Set", "Binding" })
                            if (ot.GetProperty(pn) is PropertyInfo pi) sb.Append(' ').Append(pn).Append('=').Append(pi.GetValue(op));
                        sb.Append('\n');
                    }
                }
            }
            return sb.ToString();
        }

        static Array CastArr(object[] a, Type t) { Array r = Array.CreateInstance(t, a.Length); for (int i = 0; i < a.Length; i++) r.SetValue(a[i], i); return r; }
    }
}
