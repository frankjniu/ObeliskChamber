// What every IR node (an operation or a phi) offers: its destinations and sources by index, so that passes walk both kinds
// alike.
//
// Derived from Ryujinx's IntermediateRepresentation/INode (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    interface INode
    {
        Operand Dest { get; set; }

        int DestsCount { get; }
        int SourcesCount { get; }

        Operand GetDest(int index);
        Operand GetSource(int index);

        void SetSource(int index, Operand operand);
    }
}
