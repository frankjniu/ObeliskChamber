// An AST assignment: a destination and a source, recorded as a definition of the destination and a use of the source when they
// are local variables.
//
// Derived from Ryujinx's StructuredIr/AstAssignment (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using static Ryujinx.Graphics.Shader.StructuredIr.AstHelper;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    class AstAssignment : AstNode
    {
        public IAstNode Destination { get; }

        private IAstNode _source;

        public IAstNode Source
        {
            get
            {
                return _source;
            }
            set
            {
                RemoveUse(_source, this);

                AddUse(value, this);

                _source = value;
            }
        }

        public AstAssignment(IAstNode destination, IAstNode source)
        {
            Destination = destination;
            Source = source;

            AddDef(destination, this);
        }
    }
}
