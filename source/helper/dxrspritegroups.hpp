#pragma once

#include "renderer/sprites.hpp"
#include "renderer/writer.hpp"
#include <algorithm>
#include <array>
#include <cmath>

namespace DxrReflections
{
    // Resolve the texture after the producer has assigned slots for this
    // packet. The reflection list is a filtered subset of the draw list.
    struct SpriteTexture
    {
        uint32_t slot, uvMin, uvMax, rotation;

        template<class Resident>
        static SpriteTexture Resolve(float index, const RenderScene::Billboard* draws, uint32_t count, Resident resident)
        {
            if (!(index >= 1.f && index <= float(count) && index <= float(RenderScene::MaxBillboards)) ||
                index != float(uint32_t(index))) return {};
            const auto& b = draws[uint32_t(index)-1];
            if (!(b.Opacity < 0.f) || !RenderScene::ReflectionSprites::CanReflectBillboard(b.Flags) ||
                !std::isfinite(b.Rotation)) return {};
            // Streaming can evict an atlas between frames. The analytic
            // ellipse still has the same orientation as the captured quad.
            const uint32_t packedRotation = RenderScene::PackHalf2(std::cos(b.Rotation),std::sin(b.Rotation));
            const SpriteTexture ellipse{0,0,0,packedRotation};
            if (!b.TextureSlot || b.TextureSlot > RenderScene::MaxBindlessTextures || !resident(b.TextureSlot))
                return ellipse;
            for (int i=0; i<2; ++i)
                if (!(b.UvMin[i] >= 0.f && b.UvMin[i] < b.UvMax[i] && b.UvMax[i] <= 1.f)) return ellipse;
            // Both bounds are in [0,1]. Preserve narrow tiles near the
            // upper atlas edge and reject quads collapsed by quantization.
            const auto lo = RenderScene::PackUnitUV(b.UvMin[0],b.UvMin[1]);
            const auto hi = RenderScene::PackUnitUV(b.UvMax[0],b.UvMax[1]);
            if (!((lo ^ hi) & 65535u) || !((lo ^ hi) >> 16u)) return ellipse;
            return {b.TextureSlot,lo,hi,packedRotation};
        }
    };
    static_assert(sizeof(SpriteTexture) == 16);

    // Private b1 data. Masks refer to original slots so skipping a group
    // preserves submission order, including ties in the weighted sprite tail.
    struct SpriteGroups
    {
        static constexpr uint32_t Capacity = 8;
        static_assert(RenderScene::ReflectionSprites::MaxLocal == Capacity*Capacity);
        float spheres[Capacity][4]{};
        uint32_t masks[Capacity][2]{};

        static bool Enabled(const RenderScene::Effects& fx)
        {
            return fx.Particles > Capacity && fx.Particles <= Capacity*Capacity &&
                !(fx.DisabledOptimizations & RenderScene::PerfDisable::EmptySegments);
        }

        static SpriteGroups Build(const RenderScene::Effects& fx)
        {
            SpriteGroups result{};
            if (!Enabled(fx)) return result;
            std::array<uint32_t,Capacity*Capacity> ids{};
            for (uint32_t i=0; i<fx.Particles; ++i)
            {
                ids[i] = i;
                const auto& shape = fx.ParticleShape[i];
                if (!RenderScene::ReflectionSprites::Valid(fx.Particle[i]) ||
                    !std::isfinite(shape[0]) || !std::isfinite(shape[1]) || !std::isfinite(shape[2]))
                {
                    // Older producers could submit unchecked positions. Never
                    // sort non-finite values or discard the other particles.
                    result.spheres[0][3] = -1.f;
                    return result;
                }
            }
            result.Split(fx,ids.data(),0,(fx.Particles+Capacity-1)/Capacity,fx.Particles);
            return result;
        }

    private:
        void Split(const RenderScene::Effects& fx, uint32_t* ids, uint32_t first,
            uint32_t groups, uint32_t count)
        {
            float low[3]{}, high[3]{};
            for (uint32_t j=0; j<count; ++j)
            {
                const auto& p = fx.Particle[ids[j]].Position;
                for (unsigned k=0; k<3; ++k)
                {
                    low[k] = j ? (std::min)(low[k],p[k]) : p[k];
                    high[k] = j ? (std::max)(high[k],p[k]) : p[k];
                }
            }
            if (groups > 1)
            {
                unsigned axis = 0;
                for (unsigned k=1; k<3; ++k)
                    if (high[k]-low[k] > high[axis]-low[axis]) axis = k;
                const auto left = groups/2, mid = count*left/groups;
                std::nth_element(ids,ids+mid,ids+count,[&](uint32_t a, uint32_t b) {
                    const auto x = fx.Particle[a].Position[axis], y = fx.Particle[b].Position[axis];
                    return x < y || (x == y && a < b);
                });
                Split(fx,ids,first,left,mid);
                Split(fx,ids+mid,first+left,groups-left,count-mid);
                return;
            }

            auto& sphere = spheres[first];
            for (unsigned k=0; k<3; ++k) sphere[k] = low[k]*0.5f+high[k]*0.5f;
            for (uint32_t j=0; j<count; ++j)
            {
                const auto id = ids[j];
                masks[first][id/32] |= 1u << (id&31);
                const auto& s = fx.Particle[id];
                const auto& shape = fx.ParticleShape[id];
                float distance2 = 0;
                for (unsigned k=0; k<3; ++k)
                {
                    const float d = s.Position[k]-sphere[k];
                    distance2 += d*d;
                }
                // SpriteGlow uses a minimum squared radius of 0.001. The
                // actual plane hit can lie beyond the radial proxy. A flash
                // shifts towards the ray origin by its pull distance.
                const float extent = (std::max)({0.032f,s.Radius,shape[0],shape[1]}) +
                    (std::max)(0.f,shape[2])*1.01f;
                sphere[3] = (std::max)(sphere[3],std::sqrt(distance2)+extent);
            }
        }
    };
    static_assert(sizeof(SpriteGroups) == 192 && offsetof(SpriteGroups,masks) == 128);
}
