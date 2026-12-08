// Bindings the translator reserves ahead of the game's resources, and the per-vertex output layout of vertex and
// geometry shaders run as compute. Reserved: constant buffer 0 (the support buffer) always; with transform feedback
// emulation, storage buffers 0..3 (one per feedback buffer); for vertex/geometry as compute, one constant buffer (vertex
// info), three storage buffers (vertex output, geometry vertex and index output) and 2 + 32 buffer textures (index
// buffer, topology remap, one per vertex attribute). The output layout gives each written output component a word
// offset in the vertex: position, point size, clip distances written, layer, viewport index, viewport mask, then the user
// attributes, in that order.
//
// Derived from Ryujinx's Translation/ResourceReservations (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results. Kept as it was: the viewport index slot is keyed as IoVariable.VertexIndex (so lookups for
// ViewportIndex do not find it), and the textures' set is fixed at 2.

using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.StructuredIr;
using System.Collections.Generic;
using System.Numerics;

namespace Ryujinx.Graphics.Shader.Translation
{
    public class ResourceReservations
    {
        public const int TfeBuffersCount = 4;

        public const int MaxVertexBufferTextures = 32;

        private const int TextureSetIndex = 2;

        public int VertexInfoConstantBufferBinding { get; }
        public int VertexOutputStorageBufferBinding { get; }
        public int GeometryVertexOutputStorageBufferBinding { get; }
        public int GeometryIndexOutputStorageBufferBinding { get; }
        public int IndexBufferTextureBinding { get; }
        public int TopologyRemapBufferTextureBinding { get; }

        public int ReservedConstantBuffers { get; }
        public int ReservedStorageBuffers { get; }
        public int ReservedTextures { get; }
        public int ReservedImages { get; }
        public int InputSizePerInvocation { get; }
        public int OutputSizePerInvocation { get; }
        public int OutputSizeInBytesPerInvocation => OutputSizePerInvocation * sizeof(uint);

        private readonly int _tfeBufferSbBaseBinding;
        private readonly int _vertexBufferTextureBaseBinding;

        /// <summary>Word offset in the vertex of each input and output component (vertex/geometry as compute only). Insertion order is the layout order.</summary>
        private readonly Dictionary<IoDefinition, int> _offsets;
        internal IReadOnlyDictionary<IoDefinition, int> Offsets => _offsets;

        internal ResourceReservations(bool isTransformFeedbackEmulated, bool vertexAsCompute)
        {
            ReservedConstantBuffers = 1;   // the support buffer, in every stage
            ReservedStorageBuffers = 0;
            ReservedTextures = 0;
            ReservedImages = 0;

            if (isTransformFeedbackEmulated)
            {
                _tfeBufferSbBaseBinding = 0;
                ReservedStorageBuffers = TfeBuffersCount;
            }

            if (vertexAsCompute)
            {
                VertexInfoConstantBufferBinding = ReservedConstantBuffers++;

                VertexOutputStorageBufferBinding = ReservedStorageBuffers++;
                GeometryVertexOutputStorageBufferBinding = ReservedStorageBuffers++;
                GeometryIndexOutputStorageBufferBinding = ReservedStorageBuffers++;

                IndexBufferTextureBinding = ReservedTextures;
                TopologyRemapBufferTextureBinding = ReservedTextures + 1;
                _vertexBufferTextureBaseBinding = ReservedTextures + 2;
                ReservedTextures += 2 + MaxVertexBufferTextures;
            }
        }

        /// <param name="vacInput">What the previous stage writes (geometry as compute after a vertex stage), if anything.</param>
        /// <param name="vacOutput">What this stage writes.</param>
        internal ResourceReservations(
            IGpuAccessor gpuAccessor,
            bool isTransformFeedbackEmulated,
            bool vertexAsCompute,
            IoUsage? vacInput,
            IoUsage vacOutput) : this(isTransformFeedbackEmulated, vertexAsCompute)
        {
            if (vertexAsCompute)
            {
                _offsets = new();

                if (vacInput.HasValue)
                {
                    InputSizePerInvocation = AddVertexLayout(gpuAccessor, StorageKind.Input, vacInput.Value);
                }

                OutputSizePerInvocation = AddVertexLayout(gpuAccessor, StorageKind.Output, vacOutput);
            }
        }

        /// <summary>Gives each component the usage names a word offset, from 0; returns the words per vertex.</summary>
        private int AddVertexLayout(IGpuAccessor gpuAccessor, StorageKind storageKind, IoUsage usage)
        {
            int offset = 0;

            void Add(IoVariable variable, int location = 0, int component = 0)
            {
                _offsets.Add(new IoDefinition(storageKind, variable, location, component), offset++);
            }

            for (int c = 0; c < 4; c++)
            {
                Add(IoVariable.Position, 0, c);
            }

            Add(IoVariable.PointSize);

            for (int clipMap = usage.ClipDistancesWritten; clipMap != 0; clipMap &= clipMap - 1)
            {
                Add(IoVariable.ClipDistance, 0, BitOperations.TrailingZeroCount(clipMap));
            }

            if (usage.UsesRtLayer)
            {
                Add(IoVariable.Layer);
            }

            if (usage.UsesViewportIndex && gpuAccessor.QueryHostSupportsViewportIndexVertexTessellation())
            {
                Add(IoVariable.VertexIndex);   // sic: see the header
            }

            if (usage.UsesViewportMask && gpuAccessor.QueryHostSupportsViewportMask())
            {
                Add(IoVariable.ViewportMask);
            }

            for (int userMap = usage.UserDefinedMap; userMap != 0; userMap &= userMap - 1)
            {
                int location = BitOperations.TrailingZeroCount(userMap);

                for (int c = 0; c < 4; c++)
                {
                    Add(IoVariable.UserDefined, location, c);
                }
            }

            return offset;
        }

        /// <summary>Variables stored with a component (or array) index in the layout.</summary>
        internal static bool IsVectorOrArrayVariable(IoVariable variable)
        {
            return variable is IoVariable.ClipDistance or IoVariable.Position;
        }

        public int GetTfeBufferStorageBufferBinding(int bufferIndex)
        {
            return _tfeBufferSbBaseBinding + bufferIndex;
        }

        public int GetVertexBufferTextureBinding(int vaLocation)
        {
            return _vertexBufferTextureBaseBinding + vaLocation;
        }

        public SetBindingPair GetVertexBufferTextureSetAndBinding(int vaLocation)
        {
            return new SetBindingPair(TextureSetIndex, GetVertexBufferTextureBinding(vaLocation));
        }

        public SetBindingPair GetIndexBufferTextureSetAndBinding()
        {
            return new SetBindingPair(TextureSetIndex, IndexBufferTextureBinding);
        }

        public SetBindingPair GetTopologyRemapBufferTextureSetAndBinding()
        {
            return new SetBindingPair(TextureSetIndex, TopologyRemapBufferTextureBinding);
        }

        internal bool TryGetOffset(StorageKind storageKind, int location, int component, out int offset)
        {
            return _offsets.TryGetValue(new IoDefinition(storageKind, IoVariable.UserDefined, location, component), out offset);
        }

        internal bool TryGetOffset(StorageKind storageKind, IoVariable ioVariable, int location, int component, out int offset)
        {
            return _offsets.TryGetValue(new IoDefinition(storageKind, ioVariable, location, component), out offset);
        }

        internal bool TryGetOffset(StorageKind storageKind, IoVariable ioVariable, int component, out int offset)
        {
            return _offsets.TryGetValue(new IoDefinition(storageKind, ioVariable, 0, component), out offset);
        }

        internal bool TryGetOffset(StorageKind storageKind, IoVariable ioVariable, out int offset)
        {
            return _offsets.TryGetValue(new IoDefinition(storageKind, ioVariable, 0, 0), out offset);
        }
    }
}
