# translate: our translator driver and its bookkeeping

The part of the translator around the passes, compiled into the translator assembly: the options, the shader header and
definitions, attribute usage, the resource manager and reserved bindings, the emitter context the instruction emitters
write IR through, and the driver that decodes a program, emits it, runs the passes and hands it to a back end. Each file
is derived from the Ryujinx code named in its header (MIT, Copyright (c) Ryujinx Team and Contributors; licence text in
`../licenses/LICENSE.Ryubing.MIT` and `../translator/LICENSE.txt`), restructured, with the same results: byte-identical
SPIR-V on the game corpus and the cloud checks listed in `../translator/README.md`.

The types keep Ryujinx's namespace, `Ryujinx.Graphics.Shader.Translation`, and their names: the harness and the Ampere
front end use the public ones (`Translator`, `TranslatorContext`, `TranslationOptions` and the enums), and the Maxwell
instruction emitters, the passes, the structurizer and both back ends use the rest.
