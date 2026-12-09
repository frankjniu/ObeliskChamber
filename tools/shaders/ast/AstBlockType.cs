// The kinds of AST block: do-while, if, else, else-if, the function's main block, and while.
//
// Derived from Ryujinx's StructuredIr/AstBlockType (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    enum AstBlockType
    {
        DoWhile,
        If,
        Else,
        ElseIf,
        Main,
        While,
    }
}
