// The translator's transforms: the passes that run once on each function after the optimizer, to lower what the target can't
// express directly. Each pass looks at one operation at a time and may replace it with others (helper calls, texture size
// queries, local memory accesses). This file has the pass interface and the runner; the passes are in the files named after them.
//
// Derived from Ryujinx's Translation/Transforms/ITransformPass and TransformPasses (MIT, Copyright (c) Ryujinx Team and
// Contributors) with the same results. Same results needs the same pass order and the same walk: blocks in order, operations
// front to back, each pass going on after the node it returns.

using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using Ryujinx.Graphics.Shader.Translation;
using System.Collections.Generic;

namespace Nx.Shaders.Passes
{
    interface ITransformPass
    {
        // Asked before the pass walks a function; usedFeatures is read at that moment (DrawParametersReplace can add to it).
        abstract static bool IsEnabled(IGpuAccessor gpuAccessor, ShaderStage stage, TargetLanguage targetLanguage, FeatureFlags usedFeatures);

        // Called for every operation (phis are skipped). Returns the node the walk goes on after: the node itself, or the
        // last node the pass put in its place.
        abstract static LinkedListNode<INode> RunPass(TransformContext context, LinkedListNode<INode> node);
    }

    static class TransformPasses
    {
        public static void RunPass(TransformContext context)
        {
            Run<DrawParametersReplace>(context);
            Run<ForcePreciseEnable>(context);
            Run<VectorComponentSelect>(context);
            Run<TexturePass>(context);
            Run<SharedStoreSmallIntCas>(context);
            Run<SharedAtomicSignedCas>(context);
            Run<ShufflePass>(context);
            Run<VertexToCompute>(context);
            Run<GeometryToCompute>(context);
        }

        private static void Run<TPass>(TransformContext context) where TPass : ITransformPass
        {
            if (!TPass.IsEnabled(context.GpuAccessor, context.Stage, context.TargetLanguage, context.UsedFeatures))
            {
                return;
            }

            foreach (BasicBlock block in context.Blocks)
            {
                for (LinkedListNode<INode> node = block.Operations.First; node != null; node = node.Next)
                {
                    if (node.Value is Operation)
                    {
                        node = TPass.RunPass(context, node);
                    }
                }
            }
        }
    }
}
