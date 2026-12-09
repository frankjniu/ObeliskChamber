// The base of the AST's nodes: the parent block and the node's place in that block's list.
//
// Derived from Ryujinx's StructuredIr/AstNode (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    class AstNode : IAstNode
    {
        public AstBlock Parent { get; set; }

        public LinkedListNode<IAstNode> LLNode { get; set; }
    }
}
