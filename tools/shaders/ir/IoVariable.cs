// The shader inputs and outputs that are not plain user attributes: built-ins (position, clip distances, vertex and instance
// ids, the thread and work-group ids, the subgroup masks, frag coord) and the fixed-function colours.
// The values are upstream's with SampleId added (PIXLD.MY_INDEX, formerly the spirv-pixld-iovariable patch).
//
// Derived from Ryujinx's IntermediateRepresentation/IoVariable (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader.IntermediateRepresentation
{
    enum IoVariable
    {
        Invalid,

        BackColorDiffuse,
        BackColorSpecular,
        BaseInstance,
        BaseVertex,
        ClipDistance,
        CtaId,
        DrawIndex,
        FogCoord,
        FragmentCoord,
        FragmentOutputColor,
        FragmentOutputDepth,
        FrontColorDiffuse,
        FrontColorSpecular,
        FrontFacing,
        GlobalId,
        InstanceId,
        InstanceIndex,
        InvocationId,
        Layer,
        PatchVertices,
        PointCoord,
        PointSize,
        Position,
        PrimitiveId,
        SampleId,
        SubgroupEqMask,
        SubgroupGeMask,
        SubgroupGtMask,
        SubgroupSize,
        SubgroupLaneId,
        SubgroupLeMask,
        SubgroupLtMask,
        TessellationCoord,
        TessellationLevelInner,
        TessellationLevelOuter,
        TextureCoord,
        ThreadId,
        ThreadKill,
        UserDefined,
        VertexId,
        VertexIndex,
        ViewportIndex,
        ViewportMask,
    }
}
