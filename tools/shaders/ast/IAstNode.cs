// What every AST node offers: its parent block and its place in that block's linked list.
//
// Derived from Ryujinx's StructuredIr/IAstNode (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    interface IAstNode
    {
        AstBlock Parent { get; set; }

        LinkedListNode<IAstNode> LLNode { get; set; }
    }
}
