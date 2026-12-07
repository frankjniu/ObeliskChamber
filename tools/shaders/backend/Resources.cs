// Our SPIR-V back end: resource declarations (constant and storage buffers, local and shared memory, textures, samplers, storage
// images) and a function's parameters and locals. Output order and ids match Ryujinx's CodeGen/Spirv Declarations (MIT), which this
// replaced; see Emitter.cs.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.StructuredIr;
using Ryujinx.Graphics.Shader.Translation;
using Nx.Shaders.Spirv;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using static Spv.Specification;
using SpvId = Nx.Shaders.Spirv.Instruction;

namespace Nx.Shaders.Backend
{
    static class Resources
    {
        public static void DeclareAll(Emitter e)
        {
            DeclareBuffers(e, e.Properties.ConstantBuffers.Values, storage: false);
            DeclareBuffers(e, e.Properties.StorageBuffers.Values, storage: true);
            DeclareMemories(e, e.Properties.LocalMemories, e.LocalMemories, StorageClass.Private);
            DeclareMemories(e, e.Properties.SharedMemories, e.SharedMemories, StorageClass.Workgroup);
            DeclareTextures(e, e.Properties.Textures.Values);
            DeclareImages(e, e.Properties.Images.Values);
            Interface.DeclareAll(e);
        }

        /// <summary>One Function-storage pointer parameter per argument, inputs first, then outputs.</summary>
        public static void DeclareParameters(Emitter e, StructuredFunction function)
        {
            int index = 0;

            foreach (AggregateType type in function.InArguments)
            {
                e.AddArgument(index++, e.FunctionParameter(e.TypePointer(StorageClass.Function, e.TypeOf(type))));
            }

            foreach (AggregateType type in function.OutArguments)
            {
                e.AddArgument(index++, e.FunctionParameter(e.TypePointer(StorageClass.Function, e.TypeOf(type))));
            }
        }

        public static void DeclareLocals(Emitter e, StructuredFunction function)
        {
            foreach (AstOperand local in function.Locals)
            {
                SpvId pointerType = e.TypePointer(StorageClass.Function, e.TypeOf(local.VarType));
                SpvId variable = e.Variable(pointerType, StorageClass.Function);

                e.AddLocalVariable(variable);
                e.AddLocal(local, variable);
            }
        }

        private static int SetOf(Emitter e, int set) => e.TargetApi == TargetApi.Vulkan ? set : 0;

        private static void DeclareMemories(Emitter e, IReadOnlyDictionary<int, MemoryDefinition> memories, Dictionary<int, SpvId> into, StorageClass storage)
        {
            foreach ((int id, MemoryDefinition memory) in memories)
            {
                SpvId pointerType = e.TypePointer(storage, e.TypeOf(memory.Type, memory.ArrayLength));
                SpvId variable = e.Variable(pointerType, storage);

                e.AddGlobalVariable(variable);
                into.Add(id, variable);
            }
        }

        /// <summary>
        /// Constant buffers (Block, std140 rounds fields to 16 bytes) and storage buffers (BufferBlock, 4 bytes). A struct or array
        /// type is decorated only the first time it is seen: buffers with the same layout share their types.
        /// </summary>
        private static void DeclareBuffers(Emitter e, IEnumerable<BufferDefinition> buffers, bool storage)
        {
            HashSet<SpvId> decorated = new();

            foreach (BufferDefinition buffer in buffers)
            {
                int set = SetOf(e, buffer.Set);
                int align = buffer.Layout == BufferLayout.Std140 ? 16 : 4;
                StructureField[] fields = buffer.Type.Fields;

                SpvId[] fieldTypes = new SpvId[fields.Length];
                int[] fieldOffsets = new int[fields.Length];
                int offset = 0;

                for (int i = 0; i < fields.Length; i++)
                {
                    StructureField field = fields[i];
                    int size = (field.Type.GetSizeInBytes() + align - 1) & -align;

                    fieldTypes[i] = e.TypeOf(field.Type, field.ArrayLength);
                    fieldOffsets[i] = offset;

                    if (field.Type.HasFlag(AggregateType.Array))
                    {
                        if (decorated.Add(fieldTypes[i]))
                        {
                            e.Decorate(fieldTypes[i], Decoration.ArrayStride, (LiteralInteger)size);
                        }

                        // Length 0 is a runtime array (sized by the bound buffer), only valid as the last field.
                        Debug.Assert(field.ArrayLength > 0 || i == fields.Length - 1);

                        offset += size * field.ArrayLength;
                    }
                    else
                    {
                        offset += size;
                    }
                }

                SpvId structType = e.TypeStruct(false, fieldTypes);

                if (decorated.Add(structType))
                {
                    e.Decorate(structType, storage ? Decoration.BufferBlock : Decoration.Block);

                    for (int i = 0; i < fieldOffsets.Length; i++)
                    {
                        e.MemberDecorate(structType, i, Decoration.Offset, (LiteralInteger)fieldOffsets[i]);
                    }
                }

                SpvId variable = e.Variable(e.TypePointer(StorageClass.Uniform, structType), StorageClass.Uniform);

                e.Name(variable, buffer.Name);
                e.Decorate(variable, Decoration.DescriptorSet, (LiteralInteger)set);
                e.Decorate(variable, Decoration.Binding, (LiteralInteger)buffer.Binding);
                e.AddGlobalVariable(variable);

                (storage ? e.StorageBuffers : e.ConstantBuffers).Add(buffer.Binding, variable);
            }
        }

        private static Dim DimOf(SamplerType type) => (type & SamplerType.Mask) switch
        {
            SamplerType.Texture1D => Dim.Dim1D,
            SamplerType.Texture2D => Dim.Dim2D,
            SamplerType.Texture3D => Dim.Dim3D,
            SamplerType.TextureCube => Dim.Cube,
            SamplerType.TextureBuffer => Dim.Buffer,
            _ => throw new ArgumentException($"Invalid sampler type \"{type & SamplerType.Mask}\"."),
        };

        /// <summary>The variable's pointer type: one element, a runtime array (length 0) or a fixed array.</summary>
        private static SpvId BindingPointerType(Emitter e, SpvId elementType, SpvId elementPointerType, int arrayLength)
        {
            if (arrayLength == 0)
            {
                return e.TypePointer(StorageClass.UniformConstant, e.TypeRuntimeArray(elementType));
            }

            if (arrayLength != 1)
            {
                return e.TypePointer(StorageClass.UniformConstant, e.TypeArray(elementType, e.Constant(e.U32(), arrayLength)));
            }

            return elementPointerType;
        }

        /// <summary>Textures (combined or separate sampled images) and separate samplers (<see cref="SamplerType.None"/>).</summary>
        private static void DeclareTextures(Emitter e, IEnumerable<TextureDefinition> textures)
        {
            foreach (TextureDefinition texture in textures)
            {
                int set = SetOf(e, texture.Set);
                SpvId imageType;
                SpvId sampledImageType;

                if (texture.Type != SamplerType.None)
                {
                    if ((texture.Type & SamplerType.Mask) is not (SamplerType.Texture1D or SamplerType.Texture2D or
                        SamplerType.Texture3D or SamplerType.TextureCube or SamplerType.TextureBuffer))
                    {
                        throw new InvalidOperationException($"Invalid sampler type \"{texture.Type & SamplerType.Mask}\".");
                    }

                    imageType = e.TypeImage(
                        e.F32(),
                        DimOf(texture.Type),
                        texture.Type.HasFlag(SamplerType.Shadow),
                        texture.Type.HasFlag(SamplerType.Array),
                        texture.Type.HasFlag(SamplerType.Multisample),
                        1,
                        ImageFormat.Unknown);

                    sampledImageType = e.TypeSampledImage(imageType);
                }
                else
                {
                    imageType = sampledImageType = e.TypeSampler();
                }

                SpvId elementType = texture.Separate ? imageType : sampledImageType;
                SpvId elementPointerType = e.TypePointer(StorageClass.UniformConstant, elementType);
                SpvId variable = e.Variable(BindingPointerType(e, elementType, elementPointerType, texture.ArrayLength), StorageClass.UniformConstant);

                e.Samplers.Add(new(texture.Set, texture.Binding),
                    new SamplerBinding(imageType, sampledImageType, elementPointerType, variable, texture.ArrayLength != 1, texture.Type));

                e.Name(variable, texture.Name);
                e.Decorate(variable, Decoration.DescriptorSet, (LiteralInteger)set);
                e.Decorate(variable, Decoration.Binding, (LiteralInteger)texture.Binding);
                e.AddGlobalVariable(variable);
            }
        }

        private static void DeclareImages(Emitter e, IEnumerable<TextureDefinition> images)
        {
            foreach (TextureDefinition image in images)
            {
                int set = SetOf(e, image.Set);
                Dim dim = DimOf(image.Type);

                SpvId imageType = e.TypeImage(
                    e.TypeOf(image.Format.GetComponentType()),
                    dim,
                    image.Type.HasFlag(SamplerType.Shadow),
                    image.Type.HasFlag(SamplerType.Array),
                    image.Type.HasFlag(SamplerType.Multisample),
                    AccessQualifier.ReadWrite,
                    FormatOf(image.Format));

                SpvId elementPointerType = e.TypePointer(StorageClass.UniformConstant, imageType);
                SpvId variable = e.Variable(BindingPointerType(e, imageType, elementPointerType, image.ArrayLength), StorageClass.UniformConstant);

                e.Images.Add(new(image.Set, image.Binding), new ImageBinding(imageType, elementPointerType, variable, image.ArrayLength != 1));

                e.Name(variable, image.Name);
                e.Decorate(variable, Decoration.DescriptorSet, (LiteralInteger)set);
                e.Decorate(variable, Decoration.Binding, (LiteralInteger)image.Binding);

                if (image.Flags.HasFlag(TextureUsageFlags.ImageCoherent))
                {
                    e.Decorate(variable, Decoration.Coherent);
                }

                e.AddGlobalVariable(variable);
            }
        }

        private static ImageFormat FormatOf(TextureFormat format) => format switch
        {
            TextureFormat.Unknown => ImageFormat.Unknown,
            TextureFormat.R8Unorm => ImageFormat.R8,
            TextureFormat.R8Snorm => ImageFormat.R8Snorm,
            TextureFormat.R8Uint => ImageFormat.R8ui,
            TextureFormat.R8Sint => ImageFormat.R8i,
            TextureFormat.R16Float => ImageFormat.R16f,
            TextureFormat.R16Unorm => ImageFormat.R16,
            TextureFormat.R16Snorm => ImageFormat.R16Snorm,
            TextureFormat.R16Uint => ImageFormat.R16ui,
            TextureFormat.R16Sint => ImageFormat.R16i,
            TextureFormat.R32Float => ImageFormat.R32f,
            TextureFormat.R32Uint => ImageFormat.R32ui,
            TextureFormat.R32Sint => ImageFormat.R32i,
            TextureFormat.R8G8Unorm => ImageFormat.Rg8,
            TextureFormat.R8G8Snorm => ImageFormat.Rg8Snorm,
            TextureFormat.R8G8Uint => ImageFormat.Rg8ui,
            TextureFormat.R8G8Sint => ImageFormat.Rg8i,
            TextureFormat.R16G16Float => ImageFormat.Rg16f,
            TextureFormat.R16G16Unorm => ImageFormat.Rg16,
            TextureFormat.R16G16Snorm => ImageFormat.Rg16Snorm,
            TextureFormat.R16G16Uint => ImageFormat.Rg16ui,
            TextureFormat.R16G16Sint => ImageFormat.Rg16i,
            TextureFormat.R32G32Float => ImageFormat.Rg32f,
            TextureFormat.R32G32Uint => ImageFormat.Rg32ui,
            TextureFormat.R32G32Sint => ImageFormat.Rg32i,
            TextureFormat.R8G8B8A8Unorm => ImageFormat.Rgba8,
            TextureFormat.R8G8B8A8Snorm => ImageFormat.Rgba8Snorm,
            TextureFormat.R8G8B8A8Uint => ImageFormat.Rgba8ui,
            TextureFormat.R8G8B8A8Sint => ImageFormat.Rgba8i,
            TextureFormat.R16G16B16A16Float => ImageFormat.Rgba16f,
            TextureFormat.R16G16B16A16Unorm => ImageFormat.Rgba16,
            TextureFormat.R16G16B16A16Snorm => ImageFormat.Rgba16Snorm,
            TextureFormat.R16G16B16A16Uint => ImageFormat.Rgba16ui,
            TextureFormat.R16G16B16A16Sint => ImageFormat.Rgba16i,
            TextureFormat.R32G32B32A32Float => ImageFormat.Rgba32f,
            TextureFormat.R32G32B32A32Uint => ImageFormat.Rgba32ui,
            TextureFormat.R32G32B32A32Sint => ImageFormat.Rgba32i,
            TextureFormat.R10G10B10A2Unorm => ImageFormat.Rgb10A2,
            TextureFormat.R10G10B10A2Uint => ImageFormat.Rgb10a2ui,
            TextureFormat.R11G11B10Float => ImageFormat.R11fG11fB10f,
            _ => throw new ArgumentException($"Invalid texture format \"{format}\"."),
        };
    }
}
