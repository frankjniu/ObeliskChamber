// An AST comment: the text of an IR comment (the --debug-mode instruction comments).
//
// Derived from Ryujinx's StructuredIr/AstComment (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    class AstComment : AstNode
    {
        public string Comment { get; }

        public AstComment(string comment)
        {
            Comment = comment;
        }
    }
}
