// The resources a program uses and their bindings: constant buffers by slot, storage buffers by the constant buffer word
// their address was loaded from, textures and images by handle, and the local and shared memory arrays. A resource gets
// its binding from the gpu accessor the first time it is used, and a definition (name, type, set and binding) that the
// code generators declare; at the end the used ones are listed as descriptors for the program info.
//
// Derived from Ryujinx's Translation/ResourceManager (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results, including our former ampere-resource-slots change: 32 constant buffer slots (NVN2 has 32 banks, push
// constants in c[0x18]) and 32 storage buffer slots, where upstream has 18 and 16. Same results needs the same order of
// every registration: bindings come from the accessor in first-use order, and the definitions and descriptors are listed
// in dictionary insertion order, which decides the order of SPIR-V declarations and ids.
//
// Kept as it was: a texture or image used again keeps its first binding and its merged usage flags and type are stored,
// but the definition written for that use carries only this use's type and flags.

using Ryujinx.Common;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System;
using System.Collections.Generic;
using System.Globalization;

namespace Ryujinx.Graphics.Shader.Translation
{
    class ResourceManager
    {
        // Sizes used when a program accesses local or shared memory but its header or the accessor gives 0.
        private const int DefaultLocalMemorySize = 128;
        private const int DefaultSharedMemorySize = 4096;

        // ampere-resource-slots: NVN2 uses up to 32 of each (upstream: 18 constant buffers, 16 storage buffers).
        private const int ConstantBufferSlots = 32;
        private const int StorageBufferSlots = 32;

        private static readonly string[] _stagePrefixes = { "cp", "vp", "tcp", "tep", "gp", "fp" };

        private readonly IGpuAccessor _gpuAccessor;
        private readonly ShaderStage _stage;
        private readonly string _stagePrefix;

        private readonly SetBindingPair[] _cbSlotToBinding;
        private readonly SetBindingPair[] _sbSlotToBinding;
        private uint _sbSlotsWritten;

        /// <summary>Storage buffer slots in first-use order, keyed by (constant buffer slot, offset) of their address.</summary>
        private readonly Dictionary<int, int> _sbSlots;

        private readonly HashSet<int> _usedConstantBufferBindings;

        /// <summary>Key of a texture or image: arrays also key on the type, as one buffer may hold handles of several types.</summary>
        private readonly record struct TextureInfo(int CbufSlot, int Handle, int ArrayLength, bool Separate, SamplerType Type, TextureFormat Format);

        private struct TextureMeta
        {
            public int Set;
            public int Binding;
            public bool AccurateType;   // false when the type came from a texture query, which may not know it
            public SamplerType Type;
            public TextureUsageFlags UsageFlags;
        }

        private readonly Dictionary<TextureInfo, TextureMeta> _usedTextures;
        private readonly Dictionary<TextureInfo, TextureMeta> _usedImages;

        public int LocalMemoryId { get; private set; }
        public int SharedMemoryId { get; private set; }

        public int LocalVertexDataMemoryId { get; private set; }
        public int LocalTopologyRemapMemoryId { get; private set; }
        public int LocalVertexIndexVertexRateMemoryId { get; private set; }
        public int LocalVertexIndexInstanceRateMemoryId { get; private set; }
        public int LocalGeometryOutputVertexCountMemoryId { get; private set; }
        public int LocalGeometryOutputIndexCountMemoryId { get; private set; }

        public ShaderProperties Properties { get; }

        public ResourceReservations Reservations { get; }

        public ResourceManager(ShaderStage stage, IGpuAccessor gpuAccessor, ResourceReservations reservations = null)
        {
            _gpuAccessor = gpuAccessor;
            Properties = new();
            Reservations = reservations;
            _stage = stage;
            _stagePrefix = GetShaderStagePrefix(stage);

            _cbSlotToBinding = new SetBindingPair[ConstantBufferSlots];
            _sbSlotToBinding = new SetBindingPair[StorageBufferSlots];
            _cbSlotToBinding.AsSpan().Fill(new(-1, -1));
            _sbSlotToBinding.AsSpan().Fill(new(-1, -1));

            _sbSlots = new();
            _usedConstantBufferBindings = new();
            _usedTextures = new();
            _usedImages = new();

            // The support buffer is always declared first.
            Properties.AddOrUpdateConstantBuffer(new(BufferLayout.Std140, 0, SupportBuffer.Binding, "support_buffer", SupportBuffer.GetStructureType()));

            LocalMemoryId = -1;
            SharedMemoryId = -1;
        }

        // ---- local and shared memory --------------------------------------------------------------------------------

        public void SetCurrentLocalMemory(int size, bool isUsed)
        {
            LocalMemoryId = isUsed ? Properties.AddLocalMemory(WordArray("local_memory", size, DefaultLocalMemorySize)) : -1;
        }

        public void SetCurrentSharedMemory(int size, bool isUsed)
        {
            SharedMemoryId = isUsed ? Properties.AddSharedMemory(WordArray("shared_memory", size, DefaultSharedMemorySize)) : -1;
        }

        private static MemoryDefinition WordArray(string name, int size, int defaultSize)
        {
            int bytes = size <= 0 ? defaultSize : size;

            return new MemoryDefinition(name, AggregateType.Array | AggregateType.U32, BitUtils.DivRoundUp(bytes, sizeof(uint)));
        }

        /// <summary>The private variables of vertex and geometry as compute: the vertex being written, and index or remap state.</summary>
        public void SetVertexAsComputeLocalMemories(ShaderStage stage, InputTopology inputTopology)
        {
            LocalVertexDataMemoryId = AddLocalMemory("local_vertex_data", AggregateType.Array | AggregateType.FP32, Reservations.OutputSizePerInvocation);

            if (stage == ShaderStage.Vertex)
            {
                LocalVertexIndexVertexRateMemoryId = AddLocalMemory("local_vertex_index_vr", AggregateType.U32);
                LocalVertexIndexInstanceRateMemoryId = AddLocalMemory("local_vertex_index_ir", AggregateType.U32);
            }
            else if (stage == ShaderStage.Geometry)
            {
                LocalTopologyRemapMemoryId = AddLocalMemory("local_topology_remap", AggregateType.Array | AggregateType.U32, inputTopology.InputVertexCount);
                LocalGeometryOutputVertexCountMemoryId = AddLocalMemory("local_geometry_output_vertex", AggregateType.U32);
                LocalGeometryOutputIndexCountMemoryId = AddLocalMemory("local_geometry_output_index", AggregateType.U32);
            }
        }

        private int AddLocalMemory(string name, AggregateType type, int arrayLength = 1)
        {
            return Properties.AddLocalMemory(new MemoryDefinition(name, type, arrayLength));
        }

        // ---- constant and storage buffers ---------------------------------------------------------------------------

        public int GetConstantBufferBinding(int slot)
        {
            SetBindingPair setAndBinding = _cbSlotToBinding[slot];

            if (setAndBinding.Binding < 0)
            {
                setAndBinding = _gpuAccessor.CreateConstantBufferBinding(slot);
                _cbSlotToBinding[slot] = setAndBinding;
                AddBufferDefinition(setAndBinding, $"{_stagePrefix}_c{slot.ToString(CultureInfo.InvariantCulture)}", storage: false);
            }

            return setAndBinding.Binding;
        }

        /// <summary>
        /// The binding of the storage buffer whose address is at c[sbCbSlot][sbCbOffset]: false when all slots are taken.
        /// The slot is the buffer's first-use index.
        /// </summary>
        public bool TryGetStorageBufferBinding(int sbCbSlot, int sbCbOffset, bool write, out int binding)
        {
            int key = PackSbCbInfo((byte)sbCbSlot, (ushort)sbCbOffset);

            if (!_sbSlots.TryGetValue(key, out int slot))
            {
                slot = _sbSlots.Count;

                if (slot >= _sbSlotToBinding.Length)
                {
                    binding = 0;
                    return false;
                }

                _sbSlots.Add(key, slot);
            }

            SetBindingPair setAndBinding = _sbSlotToBinding[slot];

            if (setAndBinding.Binding < 0)
            {
                setAndBinding = _gpuAccessor.CreateStorageBufferBinding(slot);
                _sbSlotToBinding[slot] = setAndBinding;
                AddBufferDefinition(setAndBinding, $"{_stagePrefix}_s{slot.ToString(CultureInfo.InvariantCulture)}", storage: true);
            }

            if (write)
            {
                _sbSlotsWritten |= 1u << slot;
            }

            binding = setAndBinding.Binding;
            return true;
        }

        public bool TryGetConstantBufferSlot(int binding, out int slot)
        {
            for (slot = 0; slot < _cbSlotToBinding.Length; slot++)
            {
                if (_cbSlotToBinding[slot].Binding == binding)
                {
                    return true;
                }
            }

            slot = 0;
            return false;
        }

        /// <summary>A constant buffer is declared when it gets a binding but only listed as a descriptor once marked used.</summary>
        public void SetUsedConstantBufferBinding(int binding)
        {
            _usedConstantBufferBindings.Add(binding);
        }

        /// <summary>
        /// Constant buffers with a binding that were marked used, by slot. Sized by the used bindings (two slots on one
        /// binding would overrun it, as before).
        /// </summary>
        public BufferDescriptor[] GetConstantBufferDescriptors()
        {
            BufferDescriptor[] descriptors = new BufferDescriptor[_usedConstantBufferBindings.Count];
            int count = 0;

            for (int slot = 0; slot < _cbSlotToBinding.Length; slot++)
            {
                SetBindingPair setAndBinding = _cbSlotToBinding[slot];

                if (setAndBinding.Binding >= 0 && _usedConstantBufferBindings.Contains(setAndBinding.Binding))
                {
                    descriptors[count++] = new BufferDescriptor(setAndBinding.SetIndex, setAndBinding.Binding, slot);
                }
            }

            return descriptors[..count];
        }

        /// <summary>Storage buffers in first-use order, with where their address comes from and whether they are written.</summary>
        public BufferDescriptor[] GetStorageBufferDescriptors()
        {
            List<BufferDescriptor> descriptors = new(_sbSlots.Count);

            foreach ((int key, int slot) in _sbSlots)
            {
                SetBindingPair setAndBinding = _sbSlotToBinding[slot];

                if (setAndBinding.Binding >= 0)
                {
                    (int sbCbSlot, int sbCbOffset) = UnpackSbCbInfo(key);
                    BufferUsageFlags flags = (_sbSlotsWritten & (1u << slot)) != 0 ? BufferUsageFlags.Write : BufferUsageFlags.None;
                    descriptors.Add(new BufferDescriptor(setAndBinding.SetIndex, setAndBinding.Binding, slot, sbCbSlot, sbCbOffset, flags));
                }
            }

            return descriptors.ToArray();
        }

        private void AddBufferDefinition(SetBindingPair setAndBinding, string name, bool storage)
        {
            // Constant buffers are declared at their full size as vec4s; storage buffers as runtime arrays of words.
            StructureType type = storage
                ? new(new[] { new StructureField(AggregateType.Array | AggregateType.U32, "data", 0) })
                : new(new[] { new StructureField(AggregateType.Array | AggregateType.Vector4 | AggregateType.FP32, "data", Constants.ConstantBufferSize / 16) });

            if (storage)
            {
                Properties.AddOrUpdateStorageBuffer(new(BufferLayout.Std430, setAndBinding.SetIndex, setAndBinding.Binding, name, type));
            }
            else
            {
                Properties.AddOrUpdateConstantBuffer(new(BufferLayout.Std140, setAndBinding.SetIndex, setAndBinding.Binding, name, type));
            }
        }

        // Storage buffer key: constant buffer slot in bits 16..23, byte offset in bits 0..15.
        private static int PackSbCbInfo(int sbCbSlot, int sbCbOffset) => sbCbOffset | (sbCbSlot << 16);

        private static (int, int) UnpackSbCbInfo(int key) => ((byte)(key >> 16), (ushort)key);

        // ---- textures and images ------------------------------------------------------------------------------------

        /// <summary>The binding of the texture or image an instruction uses, registering it (and telling the accessor) on first use.</summary>
        public SetBindingPair GetTextureOrImageBinding(
            Instruction inst,
            SamplerType type,
            TextureFormat format,
            TextureFlags flags,
            int cbufSlot,
            int handle,
            int arrayLength = 1,
            bool separate = false)
        {
            inst &= Instruction.Mask;

            bool isImage = inst.IsImage();
            bool isWrite = inst.IsImageStore();
            bool accurateType = !inst.IsTextureQuery();
            bool intCoords = isImage || flags.HasFlag(TextureFlags.IntCoords) || inst == Instruction.TextureQuerySize;
            bool coherent = flags.HasFlag(TextureFlags.Coherent);

            if (!isImage)
            {
                format = TextureFormat.Unknown;
            }

            SetBindingPair setAndBinding = RegisterTexture(cbufSlot, handle, arrayLength, type, format, isImage, intCoords, isWrite, accurateType, coherent, separate);

            _gpuAccessor.RegisterTexture(handle, cbufSlot);

            return setAndBinding;
        }

        private SetBindingPair RegisterTexture(
            int cbufSlot,
            int handle,
            int arrayLength,
            SamplerType type,
            TextureFormat format,
            bool isImage,
            bool intCoords,
            bool write,
            bool accurateType,
            bool coherent,
            bool separate)
        {
            int dimensions = type == SamplerType.None ? 0 : type.Dimensions;
            Dictionary<TextureInfo, TextureMeta> used = isImage ? _usedImages : _usedTextures;

            TextureUsageFlags usageFlags = TextureUsageFlags.None;

            if (intCoords)
            {
                // Integer coordinates need the resolution scale; it can only be applied to plain readable 2D textures.
                usageFlags |= TextureUsageFlags.NeedsScaleValue;

                if (!(_stage.SupportsRenderScale && arrayLength == 1 && !write && dimensions == 2))
                {
                    usageFlags |= TextureUsageFlags.ResScaleUnsupported;
                }
            }

            if (write)
            {
                usageFlags |= TextureUsageFlags.ImageStore;
            }

            if (coherent)
            {
                usageFlags |= TextureUsageFlags.ImageCoherent;
            }

            SamplerType keyType = arrayLength > 1 ? type : SamplerType.None;
            TextureInfo info = new(cbufSlot, handle, arrayLength, separate, keyType, format);
            TextureMeta meta = new()
            {
                AccurateType = accurateType,
                Type = type,
                UsageFlags = usageFlags,
            };

            int setIndex;
            int binding;

            if (used.TryGetValue(info, out TextureMeta existing))
            {
                used[info] = Merge(meta, existing);
                setIndex = existing.Set;
                binding = existing.Binding;
            }
            else
            {
                // An array gets a set of its own if the accessor has one (binding 0 there): fewer descriptor set updates.
                if (arrayLength > 1 && (setIndex = _gpuAccessor.CreateExtraSet()) >= 0)
                {
                    binding = 0;
                }
                else
                {
                    bool isBuffer = (type & SamplerType.Mask) == SamplerType.TextureBuffer;

                    SetBindingPair setAndBinding = isImage
                        ? _gpuAccessor.CreateImageBinding(arrayLength, isBuffer)
                        : _gpuAccessor.CreateTextureBinding(arrayLength, isBuffer);

                    setIndex = setAndBinding.SetIndex;
                    binding = setAndBinding.Binding;
                }

                meta.Set = setIndex;
                meta.Binding = binding;

                used.Add(info, meta);
            }

            // This use's type and flags (see the header), not the merged ones.
            TextureDefinition definition = new(
                setIndex,
                binding,
                arrayLength,
                separate,
                $"{_stagePrefix}_{TextureNameSuffix(isImage, type, format, cbufSlot, handle, arrayLength)}",
                meta.Type,
                info.Format,
                meta.UsageFlags);

            if (isImage)
            {
                Properties.AddOrUpdateImage(definition);
            }
            else
            {
                Properties.AddOrUpdateTexture(definition);
            }

            return new SetBindingPair(setIndex, binding);
        }

        /// <summary>
        /// "t" or "i" (plus the type's short name for arrays), then the handle's constant buffer ("tcb" when it has none)
        /// and the handle in hex; images add their format. A separate sampler (type None) is "s".
        /// </summary>
        private static string TextureNameSuffix(bool isImage, SamplerType type, TextureFormat format, int cbufSlot, int handle, int arrayLength)
        {
            string prefix = isImage ? "i" : "t";

            if (arrayLength != 1 && type != SamplerType.None)
            {
                prefix += type.ShortTypeName;
            }

            string source = cbufSlot < 0 ? $"tcb_{handle:X}" : $"cb{cbufSlot}_{handle:X}";

            if (isImage)
            {
                return $"{prefix}_{source}_{format.ToGlslFormat()}";
            }

            return type == SamplerType.None ? $"s_{source}" : $"{prefix}_{source}";
        }

        /// <summary>The existing binding, both uses' flags, and the existing type if it was accurate.</summary>
        private static TextureMeta Merge(TextureMeta meta, TextureMeta existing)
        {
            meta.Set = existing.Set;
            meta.Binding = existing.Binding;
            meta.UsageFlags |= existing.UsageFlags;

            if (existing.AccurateType)
            {
                meta.AccurateType = true;
                meta.Type = existing.Type;
            }

            return meta;
        }

        /// <summary>A size query of the texture at this binding: it needs the scale too (unless it cannot be scaled).</summary>
        public void SetUsageFlagsForTextureQuery(int binding, SamplerType type)
        {
            foreach ((TextureInfo info, TextureMeta meta) in _usedTextures)
            {
                if (meta.Binding != binding)
                {
                    continue;
                }

                TextureMeta updated = meta;
                updated.UsageFlags |= TextureUsageFlags.NeedsScaleValue;

                if (!(_stage.SupportsRenderScale && info.ArrayLength == 1 && type.Dimensions == 2))
                {
                    updated.UsageFlags |= TextureUsageFlags.ResScaleUnsupported;
                }

                _usedTextures[info] = updated;
                return;
            }
        }

        public TextureDescriptor[] GetTextureDescriptors(bool includeArrays = true)
        {
            return GetDescriptors(_usedTextures, includeArrays);
        }

        public TextureDescriptor[] GetImageDescriptors(bool includeArrays = true)
        {
            return GetDescriptors(_usedImages, includeArrays);
        }

        /// <summary>Single textures in first-use order, then (if asked) the arrays in first-use order.</summary>
        private static TextureDescriptor[] GetDescriptors(IReadOnlyDictionary<TextureInfo, TextureMeta> used, bool includeArrays)
        {
            List<TextureDescriptor> descriptors = new();
            bool hasAnyArray = false;

            foreach ((TextureInfo info, TextureMeta meta) in used)
            {
                if (info.ArrayLength > 1)
                {
                    hasAnyArray = true;
                    continue;
                }

                descriptors.Add(Descriptor(info, meta));
            }

            if (hasAnyArray && includeArrays)
            {
                foreach ((TextureInfo info, TextureMeta meta) in used)
                {
                    if (info.ArrayLength > 1)
                    {
                        descriptors.Add(Descriptor(info, meta));
                    }
                }
            }

            return descriptors.ToArray();
        }

        private static TextureDescriptor Descriptor(TextureInfo info, TextureMeta meta)
        {
            return new TextureDescriptor(
                meta.Set,
                meta.Binding,
                meta.Type,
                info.Format,
                info.CbufSlot,
                info.Handle,
                info.ArrayLength,
                info.Separate,
                meta.UsageFlags);
        }

        public bool TryGetCbufSlotAndHandleForTexture(int binding, out int cbufSlot, out int handle)
        {
            foreach ((TextureInfo info, TextureMeta meta) in _usedTextures)
            {
                if (meta.Binding == binding)
                {
                    cbufSlot = info.CbufSlot;
                    handle = info.Handle;
                    return true;
                }
            }

            cbufSlot = 0;
            handle = 0;
            return false;
        }

        public int FindTextureDescriptorIndex(int binding)
        {
            return Array.FindIndex(GetTextureDescriptors(), x => x.Binding == binding);
        }

        public int FindImageDescriptorIndex(int binding)
        {
            return Array.FindIndex(GetImageDescriptors(), x => x.Binding == binding);
        }

        public bool IsArrayOfTexturesOrImages(int binding, bool isImage)
        {
            foreach ((TextureInfo info, TextureMeta meta) in isImage ? _usedImages : _usedTextures)
            {
                if (meta.Binding == binding)
                {
                    return info.ArrayLength != 1;
                }
            }

            return false;
        }

        public static string GetShaderStagePrefix(ShaderStage stage)
        {
            uint index = (uint)stage;

            return index >= _stagePrefixes.Length ? "invalid" : _stagePrefixes[index];
        }
    }
}
