// The primitive topology a geometry shader writes (points, line strip, triangle strip), with upstream's values.
//
// Derived from Ryujinx's Ryujinx.Graphics.Shader/OutputTopology (MIT, Copyright (c) Ryujinx Team and Contributors) with the
// same results.

namespace Ryujinx.Graphics.Shader
{
    enum OutputTopology
    {
        PointList = 1,
        LineStrip = 6,
        TriangleStrip = 7,
    }

    static class OutputTopologyExtensions
    {

        extension(OutputTopology topology)
        {
            public string GlslString => topology switch
            {
                OutputTopology.LineStrip => "line_strip",
                OutputTopology.PointList => "points",
                OutputTopology.TriangleStrip => "triangle_strip",
                _ => "points",
            };
        }
    }
}
