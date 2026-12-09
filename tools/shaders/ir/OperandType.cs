// The kinds of IR operand: argument, constant, constant-buffer word, label, local variable, register, undefined.
//
// Derived from Ryujinx's IntermediateRepresentation/OperandType (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    enum OperandType
    {
        Argument,
        Constant,
        ConstantBuffer,
        Label,
        LocalVariable,
        Register,
        Undefined,
    }
}
