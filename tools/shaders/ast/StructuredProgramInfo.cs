// The structured program the back end reads: its functions (main first), the inputs and outputs it uses, and the helper
// functions it needs.
//
// Derived from Ryujinx's StructuredIr/StructuredProgramInfo (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using System.Collections.Generic;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    class StructuredProgramInfo
    {
        public List<StructuredFunction> Functions { get; }

        public HashSet<IoDefinition> IoDefinitions { get; }

        public HelperFunctionsMask HelperFunctionsMask { get; set; }

        public StructuredProgramInfo()
        {
            Functions = new List<StructuredFunction>();

            IoDefinitions = new HashSet<IoDefinition>();
        }
    }
}
