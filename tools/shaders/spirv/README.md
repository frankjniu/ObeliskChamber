# tools/shaders/spirv: our SPIR-V module writer

`Nx.Shaders.Spirv` writes the SPIR-V modules the translator's back end (`../translator/Ryujinx.Graphics.Shader/CodeGen/Spirv`) emits.
It replaced Ryujinx's `Spv.Generator`, the first piece of the translator we own outright (see `../translator/README.md`).

- `Module.cs`: sections in the order of the SPIR-V logical layout, result ids, types and constants shared by content. The rules that
  decide which ids instructions get are listed at the top: they keep the output byte-identical to what the translator wrote before.
- `Ops.cs`: one method per instruction the back end uses, operands in the order of the SPIR-V specification. Add an instruction here
  when the back end needs a new one.
- `Instruction.cs`, `Operands.cs`: instructions and their operands (ids, literal numbers, strings).
- `Khronos/spirv.cs`: the Khronos SPIR-V header (enumerants), MIT, unchanged.

The method names and signatures are the ones the back end was written against (Ryujinx's Spv.Generator, MIT, Copyright (c) Ryujinx
Team and Contributors), so the back end's code did not have to change beyond its `using` lines; the implementation is ours.

Check after a change here: `spirv_harness --warp-tests <dir>` (synthetic programs, any machine) against a build before the change,
then the corpus on a PC with `translator_regress.py` or a byte comparison of the two `spirv` folders.
