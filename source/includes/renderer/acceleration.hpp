#pragma once

#include "scene.hpp"
#include <cmath>

namespace RenderScene
{
    // Both row- and column-vector transforms have the same determinant.
    // Ignore translation and the fourth component of padded shader rows.
    constexpr float BasisDeterminant(const float* a, const float* b, const float* c)
    {
        return a[0] * (b[1] * c[2] - b[2] * c[1]) -
            a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
    }

    inline bool UsableBasis(const float* a, const float* b, const float* c)
    {
        const float determinant = BasisDeterminant(a,b,c);
        return std::isfinite(determinant) && std::abs(determinant) > 1e-8f;
    }

    // The existing wire bits share storage with other quality switches.
    // Keep host-facing build choices independent of that packed layout.
    struct AccelerationOptions
    {
        bool compactWorld = true, stableSlots = true, stableTop = true, weightedPoses = true;

        static constexpr uint32_t CompactWorld = 1u << 10, StableSlots = 1u << 18,
            StableTop = 1u << 19, WeightedPoses = 1u << 27;

        static AccelerationOptions Read(const FrameData& frame)
        {
            const auto flags = frame.Fx.Paint.DisabledQuality;
            return {!(flags & CompactWorld), !(flags & StableSlots), !(flags & StableTop), !(flags & WeightedPoses)};
        }

        void Apply(FrameData& frame) const
        {
            auto& flags = frame.Fx.Paint.DisabledQuality;
            flags &= ~(CompactWorld | StableSlots | StableTop | WeightedPoses);
            if (!compactWorld) flags |= CompactWorld;
            if (!stableSlots) flags |= StableSlots;
            if (!stableTop) flags |= StableTop;
            if (!weightedPoses) flags |= WeightedPoses;
        }
    };

    // Optional producer-side scheduling. Default to every pose. The adapter
    // supplies distances in scene units and periods in source frames.
    struct PoseCadence
    {
        float nearDistance = 0, farDistance = 0, rearCosineSquared = 1;
        uint32_t middlePeriod = 1, farPeriod = 1, rearPeriod = 1;

        bool Due(const FrameData& frame, const float (&transform)[3][4], uint64_t id, uint32_t lastSent) const
        {
            const uint32_t age = frame.FrameIndex-lastSent;
            if (!age || (frame.Flags & ReflectionFlags::ResetCache)) return true;
            const auto& axis = frame.WorldToClip[3];
            float distance2 = 0, forward = 0, length2 = 0;
            for (int k=0; k<3; ++k)
            {
                const float d = transform[k][3]-frame.EyePosition[k];
                distance2 += d*d;
                forward += d*axis[k];
                length2 += axis[k]*axis[k];
            }
            if (!std::isfinite(distance2) || distance2 <= nearDistance*nearDistance) return true;
            const bool rear = length2 > 1e-6f && forward < 0 && forward*forward > rearCosineSquared*distance2*length2;
            const auto period = rear ? rearPeriod : distance2 > farDistance*farDistance ? farPeriod : middlePeriod;
            if (period <= 1 || age >= period) return true;
            // Accept the first available packet after the phase, including
            // when the producer skips frames or only submits at half rate.
            const uint32_t phase = uint32_t(id) ^ uint32_t(id >> 32);
            return (uint64_t(frame.FrameIndex)+phase)%period < age;
        }
    };
}
