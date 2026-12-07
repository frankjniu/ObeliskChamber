# passes: our IR optimizations and transforms

Nx.Shaders.Passes, compiled into the translator assembly (it works on the translator's IR types). Each file is derived from the
Ryujinx pass named in its header (MIT, Copyright (c) Ryujinx Team and Contributors; licence text in `../licenses/LICENSE.Ryubing.MIT`
and `../translator/LICENSE.txt`), restructured, with the same results: byte-identical SPIR-V on the game corpus and the cloud checks
listed in `../translator/README.md`.
