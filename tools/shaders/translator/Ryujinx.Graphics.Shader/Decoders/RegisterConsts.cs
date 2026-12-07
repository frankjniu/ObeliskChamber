namespace Ryujinx.Graphics.Shader.Decoders
{
    static class RegisterConsts
    {
        public const int GprsCount = 255;
        public const int PredsCount = 7;
        public const int FlagsCount = 4;
        // Ampere front end: uniform registers UR0-63 and UP0-7 are kept as extra Flag registers (index 4..67, 68..75).
        public const int UniformGprsCount = 64;
        public const int UniformPredsCount = 8;
        public const int TotalCount = GprsCount + PredsCount + FlagsCount + UniformGprsCount + UniformPredsCount;

        public const int RegisterZeroIndex = GprsCount;
        public const int PredicateTrueIndex = PredsCount;
    }
}
