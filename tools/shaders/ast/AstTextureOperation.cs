// An AST texture or image operation: an operation that also carries its sampler type, format, flags, and the texture's and a
// separate sampler's set and binding.
//
// Derived from Ryujinx's StructuredIr/AstTextureOperation (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;

namespace Ryujinx.Graphics.Shader.StructuredIr
{
    class AstTextureOperation : AstOperation
    {
        public SamplerType Type { get; }
        public TextureFormat Format { get; }
        public TextureFlags Flags { get; }

        public int Set { get; }
        public int Binding { get; }
        public int SamplerSet { get; }
        public int SamplerBinding { get; }

        public bool IsSeparate => SamplerBinding >= 0;

        public AstTextureOperation(
            Instruction inst,
            SamplerType type,
            TextureFormat format,
            TextureFlags flags,
            int set,
            int binding,
            int samplerSet,
            int samplerBinding,
            int index,
            params IAstNode[] sources) : base(inst, StorageKind.None, false, index, sources, sources.Length)
        {
            Type = type;
            Format = format;
            Flags = flags;
            Set = set;
            Binding = binding;
            SamplerSet = samplerSet;
            SamplerBinding = samplerBinding;
        }

        public SetBindingPair GetTextureSetAndBinding()
        {
            return new SetBindingPair(Set, Binding);
        }

        public SetBindingPair GetSamplerSetAndBinding()
        {
            return new SetBindingPair(SamplerSet, SamplerBinding);
        }
    }
}
