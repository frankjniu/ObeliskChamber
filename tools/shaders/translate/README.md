# translate: our translator driver and its bookkeeping

The part of the translator around the passes, compiled into the translator assembly: the options, the shader header and
definitions, attribute usage, the resource manager and reserved bindings, the emitter context the instruction emitters
write IR through, the decoded program the front end hands over (`DecodedProgram.cs`) and the register types
(`Register.cs`), the resource definitions and `ShaderProperties` (the resources a program declares), the instruction and
operand type tables the structurizer types operands by (`InstructionInfo.cs`, `OperandInfo.cs`), and the driver that
emits the program, runs the passes and hands it to a back end. Each file is derived from the Ryujinx code named in its
header (MIT, Copyright (c) Ryujinx Team and Contributors; licence text in `../licenses/LICENSE.Ryubing.MIT` and
`../translator/LICENSE.txt`), restructured, with the same results: byte-identical SPIR-V on the game corpus and the
cloud checks listed in `../translator/README.md`.

The types keep Ryujinx's namespaces (`Ryujinx.Graphics.Shader.Translation`; `Decoders` and `Instructions` for the
decoded program and register types, `StructuredIr` for most definitions and the type tables) and their names: the
harness and the Ampere front end use the public ones (`TranslatorContext`, `TranslationOptions` and the enums), and the
Ampere front end, the passes, the structurizer and the back end use the rest.
