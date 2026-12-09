// The IR's boolean constants: false is 0 and true is all ones (-1), as the hardware's predicates are moved into registers.
//
// Derived from Ryujinx's IntermediateRepresentation/IrConsts (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    static class IrConsts
    {
        public const int False = 0;
        public const int True = -1;
    }
}
