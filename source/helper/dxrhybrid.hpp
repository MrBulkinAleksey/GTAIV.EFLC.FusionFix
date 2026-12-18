#pragma once

#include "renderer/scene.hpp"
#include "dxrbuildplan.hpp"
#include "dxrsuncache.hpp"
#include "dxrflags.hlsli"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <span>

namespace DxrReflections
{
    // Consume fenced GPU samples only. Require sustained load before changing
    // the sampling rate, and restore detail more slowly than we remove it.
    struct CameraBudget
    {
        unsigned level=0, over=0, under=0;
        void Observe(double ratio)
        {
            over = ratio > 1.08 ? over+1 : 0;
            under = ratio < 0.86 ? under+1 : 0;
            if (over >= (ratio > 1.5 ? 6u : 12u))
            {
                level=(std::min)(8u,level+1);
                over=0;
            }
            if (under >= 24)
            {
                if (level) --level;
                under=0;
            }
        }
        float Pressure() const { return float(level)*0.125f; }
    };

    struct HitQueueLayout
    {
        static constexpr uint32_t Limit = (192u << 20) / HitPacketBytes;
        static constexpr uint32_t ArgsBytes = MaxHitBatches * 2u * 3u * sizeof(uint32_t);
        // Keep full rows of 8x8 camera groups together for the solar producer.
        static constexpr uint32_t BatchSize(uint32_t width, uint32_t height)
        {
            if (!width || !height || width > Limit / 8u) return 0;
            const uint64_t count = uint64_t(width)*height;
            if (count <= Limit) return uint32_t(count);
            const uint32_t capacity = Limit / (8u*width) * (8u*width);
            return count <= uint64_t(capacity)*MaxHitBatches ? capacity : 0u;
        }
    };

    // A generation occupies a power of two for masked addressing. Keep the
    // old capacity as a fallback and bound the extra allocation to 9 MiB.
    struct LayerHistoryLayout
    {
        static constexpr uint32_t Mirrors=262144u, Small=65536u, Stride=24u;
        static constexpr uint32_t Film(uint32_t width,uint32_t height)
        {
            const uint64_t pixels=uint64_t(width)*height;
            return pixels>16ull*Small ? 4u*Small : pixels>8ull*Small ? 2u*Small : Small;
        }
        static constexpr uint32_t Bytes(uint32_t film) { return 2u*(Mirrors+film)*Stride; }
    };

    // CPU scheduling data. The two jobs are a static
    // cube and an optional moving overlay. Shading uses per-light bindings.
    struct HybridInfo
    {
        static constexpr uint32_t Maps = HybridMaps, Film = HybridFilm, GI = HybridGI, Census = HybridCensus;
        uint32_t features = 0, lights[2]{}, refresh = 0;
    };
    static_assert(SampleDirect == RenderScene::CameraSampling::Direct);
    static_assert(SampleSecondary == RenderScene::CameraSampling::Secondary);
    static_assert(SampleTree == RenderScene::CameraSampling::Tree);
    static_assert(MovingShadows == RenderScene::CameraSampling::MovingShadows);
    static_assert(MirrorLayer == RenderScene::CameraSampling::MirrorLayer);
    static_assert(ReferenceFrame == RenderScene::CameraSampling::Reference);
    static_assert(SampleDiffuseContinuation == RenderScene::CameraSampling::DiffuseContinuation);
    static_assert(NoFilmLighting == RenderScene::CameraSampling::NoFilmLighting);

    static_assert(SkipDiffuseCache == RenderScene::CameraSampling::NoWorldDiffuse);
    static_assert(SkipScreenLookup == RenderScene::CameraSampling::NoScreenLookup);
    static_assert(SkipWorldInterpolation == RenderScene::CameraSampling::NoWorldInterpolation);
    static_assert(ConfidenceCache == RenderScene::CameraSampling::ConfidenceCache);
    static_assert(AdaptiveGi == RenderScene::CameraSampling::AdaptiveGi);
    static_assert(RegularizePaths == RenderScene::CameraSampling::RegularizePaths);
    static_assert(LampVisibility == RenderScene::CameraSampling::LampVisibility);
    static_assert(GuideLamps == RenderScene::CameraSampling::GuideLamps);
    static_assert(AdaptiveDi == RenderScene::CameraSampling::AdaptiveDi);
    static_assert(VariableGiRate == RenderScene::CameraSampling::VariableGiRate);
    static_assert(PairedIrradiance == RenderScene::CameraSampling::PairedIrradiance);
    static_assert(CoarseIrradiance == RenderScene::CameraSampling::CoarseIrradiance);
    static_assert(SobolCamera == RenderScene::CameraSampling::SobolCamera);
    static_assert(BlueCamera == RenderScene::CameraSampling::BlueCamera);
    static_assert(RoughParent == RenderScene::CameraSampling::RoughParent);
    static_assert(ExactReflectionLights == RenderScene::CameraSampling::ExactReflections);

    // Aggregate every fenced census, including lamps that are absent
    // from the per-source log between periodic full snapshots.
    struct ShadowWork
    {
        static constexpr const char* Groups[]={"static_lamp","moving_light","window_light","other_light"};
        static constexpr const char* Fields[]={"mapped","queries","blocked","lit","refreshes","timed","refresh_ns"};
        static constexpr size_t ColumnCount=std::size(Groups)*std::size(Fields);
        std::array<std::array<uint64_t,std::size(Fields)>,std::size(Groups)> values{};
        bool valid=false;

        void Add(uint32_t flags, const uint32_t* row, bool refresh, double refreshMs)
        {
            namespace F=RenderScene::LightFlags;
            const size_t group=(flags & F::Window) ? 2 :
                (flags & (F::MovingSource|F::Emergency)) ? 1 : (flags & F::Lamp) ? 0 : 3;
            auto& counters=values[group];
            // Map hits include both lit and occluded results.
            for (size_t j=0;j<4;++j) counters[j]+=row[j+4];
            if (!refresh) return;
            ++counters[4];
            if (refreshMs>0.0 && std::isfinite(refreshMs))
            {
                ++counters[5];
                counters[6]+=uint64_t(refreshMs*1e6+0.5);
            }
        }
    };

    struct LampShadowCache
    {
        using Light = RenderScene::Light;
        static constexpr unsigned Static = ShadowLayout::MovingLampStart, Dynamic = 8;
        static constexpr unsigned Width = ShadowLayout::LampWidth, Height = SunCache::Height;
        using Rect = ShadowLayout::ShadowRect;
        static constexpr Rect Address(unsigned slot, unsigned face)
        {
            return ShadowLayout::LampAddress(2u+6u*slot+face);
        }
        using FaceKeys = std::array<uint32_t,6>;
        struct Tile
        {
            float position[3]{}, inverseRadius=0;
            uint32_t epoch=0, key=0, frame=0, seen=0, faces=0;
            FaceKeys keys{};
            bool bounded=false;
            bool valid=false;
            bool Matches(const Light& l,uint32_t scene) const
            {
                return valid && epoch==scene && inverseRadius==l.InverseRadius &&
                    !std::memcmp(position,l.Position,sizeof(position));
            }
        };
        struct Job { unsigned slot=0, faces=0; };
        Tile tiles[Static+Dynamic]{};
        Job jobs[2]{};
        // Bits 0..6: static slot+1, 7..10: overlay+1, 11..16: moving faces.
        // A set face without a current overlay must use a visibility ray.
        std::array<uint32_t,RenderScene::MaxLights> bindings{};
        unsigned mapped=0, tiers[3]{}, overlays=0, fallbackFaces=0;

        static unsigned Tier(float distance,unsigned prior)
        {
            if (distance < (prior==0 ? 27.f : 24.f)) return 0;
            if (distance < (prior==1 ? 62.f : 56.f)) return 1;
            return 2;
        }

        static unsigned Faces(const DxrScene::LampCaster& box,const float* pos)
        {
            // A face can see the box if its largest forward depth reaches
            // the minimum absolute distance to each of the other axes.
            unsigned mask=0;
            float lo[3],hi[3],gap[3];
            for (unsigned a=0;a<3;++a)
            {
                lo[a]=box.low[a]-pos[a]-0.05f;
                hi[a]=box.high[a]-pos[a]+0.05f;
                gap[a]=(std::max)({0.f,lo[a],-hi[a]});
            }
            for (unsigned a=0;a<3;++a)
            {
                const float edge=(std::max)(gap[(a+1)%3],gap[(a+2)%3]);
                if (hi[a]>=edge) mask|=1u<<(2*a);
                if (-lo[a]>=edge) mask|=2u<<(2*a);
            }
            return mask;
        }

        void Prepare(HybridInfo& info, std::span<const Light> lights, const float* eye,
            const float* origin, const uint32_t* geometry, const uint32_t* moving, uint32_t frame, uint32_t epoch,
            std::span<const DxrScene::LampCaster> casters = {}, std::span<const float> demand = {}, unsigned level=0)
        {
            namespace F = RenderScene::LightFlags;
            info.lights[0]=info.lights[1]=info.refresh=0;
            bindings.fill(0);
            mapped=overlays=fallbackFaces=0;
            tiers[0]=tiers[1]=tiers[2]=0;
            jobs[0]=jobs[1]={};
            struct Candidate { float score; unsigned id,tier; };
            std::array<Candidate,RenderScene::MaxLights> candidates{};
            unsigned count=0;
            for (unsigned i=0;i<lights.size() && i<bindings.size();++i)
            {
                const auto& l=lights[i];
                const bool casts=(l.Flags&F::Fill) ? (l.Flags&F::OccludeFill)!=0 : (l.Flags&F::Lamp)!=0;
                if (!casts || (l.Flags&(F::MovingSource|F::Emergency|F::Cinematic|F::Window|F::FixedSource)) ||
                    l.HalfSpacing>0 || !(l.InverseRadius>=1.f/48.f && l.InverseRadius<1.f)) continue;
                float d2=0;
                for (int a=0;a<3;++a)
                {
                    float d=l.Position[a]-eye[a];
                    d2+=d*d;
                }
                if (!(d2<96.f*96.f)) continue;
                const float factor=i<demand.size()?demand[i]:1.f;
                const float score=factor*(std::max)({l.Color[0],l.Color[1],l.Color[2]})/(1.f+d2*l.InverseRadius*l.InverseRadius);
                if (!(score>0)) continue;
                unsigned prior=3;
                for (unsigned j=0;j<Static;++j)
                    if (tiles[j].Matches(l,epoch)) { prior=j<8?0:j<32?1:2; break; }
                candidates[count++]={score*(prior<3?1.1f:1.f),i,Tier(std::sqrt(d2),prior)};
            }
            std::sort(candidates.begin(),candidates.begin()+count,[](const Candidate& a,const Candidate& b){
                return a.score!=b.score?a.score>b.score:a.id<b.id;
            });
            bool claimed[Static+Dynamic]{};
            auto reserve=[&](unsigned begin,unsigned end,const Light& l) {
                unsigned best=end;
                for (unsigned j=begin;j<end;++j)
                {
                    if (claimed[j]) continue;
                    if (tiles[j].Matches(l,epoch)) return j;
                    if (best==end || !tiles[j].valid || (tiles[best].valid &&
                        frame-tiles[j].seen>frame-tiles[best].seen)) best=j;
                }
                return best;
            };
            auto schedule=[&](unsigned job,unsigned slot,unsigned id,uint32_t key,unsigned faces) {
                const auto& l=lights[id];
                auto& tile=tiles[slot];
                tile.valid=false;
                std::memcpy(tile.position,l.Position,sizeof(tile.position));
                tile.inverseRadius=l.InverseRadius;
                tile.frame=frame;
                tile.epoch=epoch;
                tile.key=key;
                tile.faces=faces;
                jobs[job]={slot,faces};
                info.refresh|=1u<<job;
                info.lights[job]=id+1;
            };
            constexpr unsigned ranges[]={0,8,32,Static};
            unsigned admitted[3]{};
            // Reserve alternating slots for cube bakes and moving casters.
            // Deferred static cubes stay unbound until the draw completes.
            const unsigned period = level>=6 ? 4u : level>=3 ? 2u : 1u;
            struct Pending { unsigned id,slot,faces,dirty; uint32_t age; FaceKeys keys; };
            Pending pending{};
            // Resolve at most one dirty overlay after ranking. Rotate by
            // age so continuous movement at the nearest light cannot starve
            // every other lamp. Unscheduled faces use traced visibility.
            for (unsigned n=0;n<count;++n)
            {
                const auto i=candidates[n].id,tier=candidates[n].tier;
                const auto& l=lights[i];
                const auto begin=ranges[tier],end=ranges[tier+1];
                if (admitted[tier]>=end-begin) continue;
                ++admitted[tier];
                const auto slot=reserve(begin,end,l);
                if (slot==end) continue;
                const float radius=1.f/l.InverseRadius;
                int lo[2],hi[2];
                for (int a=0;a<2;++a)
                {
                    const float pos=l.Position[a]-origin[a];
                    lo[a]=std::clamp(int(std::floor((pos-radius)/24.f)),0,15);
                    hi[a]=std::clamp(int(std::floor((pos+radius)/24.f)),0,15);
                }
                uint32_t key=0,faces=0;
                for (int y=lo[1];y<=hi[1];++y)
                    for (int x=lo[0];x<=hi[0];++x)
                    {
                        const int cell=y*16+x;
                        key=(key^geometry[cell])*16777619u;
                    }
                auto& base=tiles[slot];
                if (!base.Matches(l,epoch) || base.key!=key || frame-base.frame>=240u)
                {
                    if ((info.refresh&1u) || frame%period) continue;
                    for (unsigned j=0;j<Static;++j)
                        if (!claimed[j] && tiles[j].Matches(l,epoch)) tiles[j].valid=false;
                    schedule(0,slot,i,key,63u);
                }
                claimed[slot]=true;
                base.seen=frame;
                ++mapped;
                ++tiers[tier];
                bindings[i]=slot+1;
                // With incomplete bounds never assume an empty face.
                FaceKeys keys{};
                if (moving) faces=63u;
                else for (const auto& caster:casters)
                    if (caster.Overlaps(l.Position,radius+0.05f))
                    {
                        const unsigned affected=Faces(caster,l.Position);
                        faces|=affected;
                        for (unsigned f=0;f<6;++f)
                            if (affected&(1u<<f)) keys[f]=(keys[f]^caster.key)*16777619u;
                    }
                if (!faces) continue;
                bindings[i]|=faces<<11u;
                const unsigned layer=reserve(Static,Static+Dynamic,l);
                if (layer==Static+Dynamic) { fallbackFaces+=std::popcount(faces); continue; }
                auto& overlay=tiles[layer];
                // Keep untouched faces only for the same projection. Expire
                // the entire overlay periodically for deforming casters.
                unsigned dirty=faces;
                if (!moving && overlay.bounded && overlay.Matches(l,epoch) && frame-overlay.frame<4u)
                    for (unsigned f=0;f<6;++f)
                        if ((overlay.faces&(1u<<f)) && overlay.keys[f]==keys[f]) dirty&=~(1u<<f);
                claimed[layer]=true;
                if (dirty)
                {
                    const uint32_t age=overlay.Matches(l,epoch)?frame-overlay.frame:UINT32_MAX;
                    if (!pending.faces || age>pending.age) pending={i,layer,faces,dirty,age,keys};
                    fallbackFaces+=std::popcount(faces);
                    continue;
                }
                overlay.seen=frame;
                bindings[i]|=(layer-Static+1)<<7u;
                ++overlays;
            }
            if (pending.faces && (period==1 || (frame&1u)))
            {
                auto& tile=tiles[pending.slot];
                const uint32_t lastFull = tile.frame;
                schedule(1,pending.slot,pending.id,0,pending.dirty);
                if (pending.dirty!=pending.faces) tile.frame=lastFull;
                tile.faces=pending.faces;
                tile.bounded=!moving;
                tile.keys=pending.keys;
                tile.seen=frame;
                bindings[pending.id]|=(pending.slot-Static+1)<<7u;
                fallbackFaces-=std::popcount(pending.faces);
                ++overlays;
            }
        }

        // Other frames cannot reuse a scheduled tile until its final draw.
        void Complete(unsigned job) { tiles[jobs[job].slot].valid=true; }
    };
}
