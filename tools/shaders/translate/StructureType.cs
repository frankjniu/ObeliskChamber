// A structure type for a declared buffer: its fields (type, name, array length) in order.
//
// Derived from Ryujinx's StructuredIr/StructureType (MIT, Copyright (c) Ryujinx Team and Contributors) with the same results.

using Ryujinx.Graphics.Shader.Translation;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    readonly struct StructureField
    {
        public AggregateType Type { get; }
        public string Name { get; }
        public int ArrayLength { get; }

        public StructureField(AggregateType type, string name, int arrayLength = 1)
        {
            Type = type;
            Name = name;
            ArrayLength = arrayLength;
        }
    }

    class StructureType
    {
        public StructureField[] Fields { get; }

        public StructureType(StructureField[] fields)
        {
            Fields = fields;
        }
    }
}
