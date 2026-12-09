// Which user attributes (generic vertex inputs and outputs, and per-patch ones for tessellation) a program reads and
// writes, and what the next stage reads when the caller links two stages. From that: outputs the next stage does not
// read can be skipped, geometry passthrough attributes are known, and per-patch attributes get locations that do not
// overlap the regular ones (shared with the next stage, so both agree).
//
// Derived from Ryujinx's Translation/AttributeUsage (MIT, Copyright (c) Ryujinx Team and Contributors) with the same
// results. The per-patch sets are hash sets as before: linking adds the next stage's set to this one's outputs, and the
// order locations are given in follows that set's order.

using System;
using System.Collections.Generic;
using System.Numerics;

namespace Ryujinx.Graphics.Shader.Translation
{
    class AttributeUsage
    {
        private readonly IGpuAccessor _gpuAccessor;

        private int _nextUsedInputAttributes;
        private int _thisUsedInputAttributes;
        private Dictionary<int, int> _perPatchAttributeLocations;

        public bool NextUsesFixedFuncAttributes { get; private set; }
        public int UsedInputAttributes { get; private set; }
        public int UsedOutputAttributes { get; private set; }
        public HashSet<int> UsedInputAttributesPerPatch { get; }
        public HashSet<int> UsedOutputAttributesPerPatch { get; }
        public HashSet<int> NextUsedInputAttributesPerPatch { get; private set; }
        public int PassthroughAttributes { get; private set; }

        /// <summary>One bit per component (attribute * 4 + component) the next stage reads.</summary>
        public UInt128 NextInputAttributesComponents { get; private set; }

        /// <summary>One bit per component (attribute * 4 + component) this stage reads.</summary>
        public UInt128 ThisInputAttributesComponents { get; private set; }

        public AttributeUsage(IGpuAccessor gpuAccessor)
        {
            _gpuAccessor = gpuAccessor;

            UsedInputAttributesPerPatch = [];
            UsedOutputAttributesPerPatch = [];
        }

        public void SetInputUserAttribute(int index, int component)
        {
            int mask = 1 << index;

            UsedInputAttributes |= mask;
            _thisUsedInputAttributes |= mask;
            ThisInputAttributesComponents |= UInt128.One << (index * 4 + component);
        }

        public void SetInputUserAttributePerPatch(int index)
        {
            UsedInputAttributesPerPatch.Add(index);
        }

        public void SetOutputUserAttribute(int index)
        {
            UsedOutputAttributes |= 1 << index;
        }

        public void SetOutputUserAttributePerPatch(int index)
        {
            UsedOutputAttributesPerPatch.Add(index);
        }

        /// <summary>
        /// Links this stage to the next. Without geometry passthrough, every input of the next stage becomes an output
        /// here (declared even if this stage never writes it); with it, the inputs this stage does not write pass through.
        /// Per-patch outputs then get the lowest regular locations left free, in set order.
        /// </summary>
        public void MergeFromNextStage(bool gpPassthrough, bool nextUsesFixedFunctionAttributes, AttributeUsage nextStage)
        {
            NextInputAttributesComponents = nextStage.ThisInputAttributesComponents;
            NextUsedInputAttributesPerPatch = nextStage.UsedInputAttributesPerPatch;
            NextUsesFixedFuncAttributes = nextUsesFixedFunctionAttributes;

            _nextUsedInputAttributes = nextStage.UsedInputAttributes;

            if (gpPassthrough)
            {
                PassthroughAttributes = nextStage.UsedInputAttributes & ~UsedOutputAttributes;
            }
            else
            {
                UsedOutputAttributes |= nextStage.UsedInputAttributes;
                UsedOutputAttributesPerPatch.UnionWith(nextStage.UsedInputAttributesPerPatch);
            }

            if (UsedOutputAttributesPerPatch.Count == 0)
            {
                return;
            }

            Dictionary<int, int> locations = new();
            int freeMask = ~UsedOutputAttributes;

            foreach (int attr in UsedOutputAttributesPerPatch)
            {
                int location = BitOperations.TrailingZeroCount(freeMask);
                if (location == 32)
                {
                    _gpuAccessor.Log($"No enough free locations for patch input/output 0x{attr:X}.");
                    break;
                }

                locations.Add(attr, location);
                freeMask &= ~(1 << location);
            }

            // Both stages read the same map.
            _perPatchAttributeLocations = locations;
            nextStage._perPatchAttributeLocations = locations;
        }

        public int GetPerPatchAttributeLocation(int index)
        {
            if (_perPatchAttributeLocations != null && _perPatchAttributeLocations.TryGetValue(index, out int location))
            {
                return location;
            }

            return index;
        }

        /// <summary>
        /// False only for a user attribute output the next stage does not read, and only when the next stage uses fixed
        /// function attributes (a conservative check: true is always safe).
        /// </summary>
        public bool IsUsedOutputAttribute(int attr)
        {
            if (NextUsesFixedFuncAttributes && attr >= AttributeConsts.UserAttributeBase && attr < AttributeConsts.UserAttributeEnd)
            {
                int index = (attr - AttributeConsts.UserAttributeBase) >> 4;

                return (_nextUsedInputAttributes & (1 << index)) != 0;
            }

            return true;
        }

        /// <summary>
        /// The index'th user attribute location (from 0) that the next stage (isOutput) or this stage does not read, or -1
        /// if there are not that many (kept from upstream: when the search fills the last free bit it returns that bit, e.g. mask
        /// 0x7FFFFFFF and index 1 gives 31). Fixed function attributes are put there.
        /// </summary>
        public int GetFreeUserAttribute(bool isOutput, int index)
        {
            int useMask = isOutput ? _nextUsedInputAttributes : _thisUsedInputAttributes;
            int bit = -1;

            while (useMask != -1)
            {
                bit = BitOperations.TrailingZeroCount(~useMask);

                if (bit == 32)
                {
                    bit = -1;
                    break;
                }

                if (index < 1)
                {
                    break;
                }

                useMask |= 1 << bit;
                index--;
            }

            return bit;
        }

        public void SetAllInputUserAttributes()
        {
            UsedInputAttributes |= Constants.AllAttributesMask;
            ThisInputAttributesComponents |= ~UInt128.Zero >> (128 - Constants.MaxAttributes * 4);
        }

        public void SetAllOutputUserAttributes()
        {
            UsedOutputAttributes |= Constants.AllAttributesMask;
        }
    }
}
