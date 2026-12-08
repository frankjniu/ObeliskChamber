// A translated program: its info and its code (SPIR-V bytes).
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/ShaderProgram (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

using Ryujinx.Graphics.Shader.Translation;

namespace Ryujinx.Graphics.Shader
{
    public class ShaderProgram
    {
        public ShaderProgramInfo Info { get; }
        public TargetLanguage Language { get; }

        public byte[] BinaryCode { get; }

        public ShaderProgram(ShaderProgramInfo info, TargetLanguage language, byte[] binaryCode)
        {
            Info = info;
            Language = language;
            BinaryCode = binaryCode;
        }
    }
}
