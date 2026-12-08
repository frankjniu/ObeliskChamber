// Where a load, store or atomic goes: inputs and outputs (per vertex or per patch), constant and storage buffers, local,
// shared and global memory (with the 8- and 16-bit shared and global variants), and the small tests on them.
//
// Derived from Ryujinx's IntermediateRepresentation/StorageKind (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    enum StorageKind
    {
        None,
        Input,
        InputPerPatch,
        Output,
        OutputPerPatch,
        ConstantBuffer,
        StorageBuffer,
        LocalMemory,
        SharedMemory,
        SharedMemory8, // TODO: Remove this and store type as a field on the Operation class itself.
        SharedMemory16, // TODO: Remove this and store type as a field on the Operation class itself.
        GlobalMemory,
        GlobalMemoryS8, // TODO: Remove this and store type as a field on the Operation class itself.
        GlobalMemoryS16, // TODO: Remove this and store type as a field on the Operation class itself.
        GlobalMemoryU8, // TODO: Remove this and store type as a field on the Operation class itself.
        GlobalMemoryU16, // TODO: Remove this and store type as a field on the Operation class itself.
    }

    static class StorageKindExtensions
    {
        public static bool IsInputOrOutput(this StorageKind storageKind)
        {
            return storageKind is StorageKind.Input or
                   StorageKind.InputPerPatch or
                   StorageKind.Output or
                   StorageKind.OutputPerPatch;
        }

        public static bool IsOutput(this StorageKind storageKind)
        {
            return storageKind is StorageKind.Output or
                   StorageKind.OutputPerPatch;
        }

        public static bool IsPerPatch(this StorageKind storageKind)
        {
            return storageKind is StorageKind.InputPerPatch or
                   StorageKind.OutputPerPatch;
        }
    }
}
