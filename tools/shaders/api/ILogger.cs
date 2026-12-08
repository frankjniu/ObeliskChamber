// Where the translator's messages go: Log(message), which by default writes nothing.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/ILogger (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

namespace Ryujinx.Graphics.Shader.CodeGen
{
    /// <summary>
    /// Shader code generation logging interface.
    /// </summary>
    public interface ILogger
    {
        /// <summary>
        /// Prints a log message.
        /// </summary>
        /// <param name="message">Message to print</param>
        void Log(string message)
        {
            // No default log output.
        }
    }
}
