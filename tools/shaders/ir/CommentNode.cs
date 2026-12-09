// An IR comment: an Instruction.Comment operation carrying text (the --debug-mode instruction comments); the structurizer
// keeps it as an AstComment and the SPIR-V back end emits nothing for it.
//
// Derived from Ryujinx's IntermediateRepresentation/CommentNode (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    class CommentNode : Operation
    {
        public string Comment { get; }

        public CommentNode(string comment) : base(Instruction.Comment, null)
        {
            Comment = comment;
        }
    }
}
