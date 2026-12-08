// A local or shared memory array the program declares: name, element type and length.
//
// Derived from Ryujinx's StructuredIr/MemoryDefinition (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using Ryujinx.Graphics.Shader.Translation;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    readonly struct MemoryDefinition
    {
        public string Name { get; }
        public AggregateType Type { get; }
        public int ArrayLength { get; }

        public MemoryDefinition(string name, AggregateType type, int arrayLength = 1)
        {
            Name = name;
            Type = type;
            ArrayLength = arrayLength;
        }
    }
}
