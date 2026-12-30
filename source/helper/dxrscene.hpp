#pragma once

#include <d3d12.h>
#include "d3d12_fence.hpp"
#include "dxr_Skin.h"
#include "dxr_Scatter.h"
#include "dxr_ReduceTexture.h"
#include "dxr_GatherInstances.h"
#include "dxr_Faces.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cmath>
#include <climits>
#include <chrono>
#include <future>
#include <memory>
#include <cstdio>
#include <cwchar>
#include <map>
#include <iterator>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <string>
#include <unordered_map>
#include <optional>
#include <unordered_set>
#include <vector>
#include <shlobj.h>
#include "renderer/geometry_stream.hpp"
#include "renderer/irradiance_grid.hpp"
#include "renderer/writer.hpp"
#include "renderer/residency.hpp"
#include "renderer/acceleration.hpp"
#include "effectorder.hpp"
#include "dxrbuildplan.hpp"
#include "dxropacity.hpp"
#include "dxrglassbounds.hpp"
#include "dxrlightbudget.hpp"
#include "dxrinstance.hlsli"
#include "dxremissionhistory.hpp"
#include "surface_atlas.hpp"

// The ray scene is built in the helper's direct queue, before Evaluate. Like the FEAR renderer, new meshes get a
// BLAS once, and the TLAS is rebuilt when the list of instances changes. Per-triangle octahedral normals, packed
// half2 UVs, diffuse textures, and per-instance metadata are uploaded alongside the TLAS for DXR reflection shading.
namespace DxrScene
{
    namespace Protocol = RenderScene;

    inline D3D12_STATIC_SAMPLER_DESC LinearClampSampler()
    {
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        return sampler;
    }
    using Microsoft::WRL::ComPtr;
    // Additional membership on ordinary world instances, shared by
    // primary ray queries and the indexed visibility pass.
    constexpr uint32_t CameraMask = 0x20u;
    using LogFunction = void (*)(const char*, ...);

#if defined(D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT) && D3D12_SDK_VERSION >= 619
    inline bool SupportsOpacityMaps(ID3D12Device* device)
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
        return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,&options,sizeof(options))) &&
            options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
    }
#define FF_DXR_OMM 1
#endif

    class Scene
    {
    public:
        struct TextureMeta
        {
            float scale;
            uint32_t opacity[4];
        };
        static_assert(sizeof(TextureMeta) == TextureMetaStride && offsetof(TextureMeta,opacity) == TextureOpacityOffset);
        static constexpr uint64_t TextureTableBytes = TextureSlotCount * TextureMetaStride;
        static_assert(SurfaceAtlas::Side == 256 && SurfaceAtlas::Count == 4 && SurfaceAtlas::Levels == 5);
        static_assert(Protocol::MaxBindlessTextures == Protocol::MaxTextureSlots);
        static_assert(Protocol::MaxTextureSlots == TextureSlotCount && std::has_single_bit(TextureSlotCount));

        explicit Scene(bool allowStableTop = true, std::future<void>* release = nullptr)
            : stableTopSupported(allowStableTop), releaseJob(release) {}

        ~Scene()
        {
            if (event)
            {
                if (paging.value) D3D12Sync::WaitForFence(paging.fence.Get(),paging.value,event,2000);
                if (fenceValue) D3D12Sync::WaitForFence(fence.Get(), fenceValue, event, 2000);
                CloseHandle(event);
            }
            if (sceneUploadRing && sceneUploadRingMapped)
            {
                sceneUploadRing->Unmap(0, nullptr);
                sceneUploadRingMapped = nullptr;
            }
        }

        // The adapter retains the packet through Execute and completion feedback.
        // GPU staging owns its copies after submission.
        void Update(Protocol::Packet& packet, ID3D12Device* adapter, ID3D12CommandQueue* direct, LogFunction log, bool warmingUp,
            ID3D12Fence* waitBefore = nullptr, uint64_t waitBeforeValue = 0, uint64_t releaseHeadroom = 0)
        {
            shared = &packet;
            freshBottoms = poseRefits = poseReuse = frameCompactCount = 0;
            queriedBytes = 0;
            detail.tlas = 0;
            if (shared->Signature != Protocol::Magic ||
                shared->Result == Protocol::Status::Unsupported || shared->Result == Protocol::Status::Failed)
                return;
            if (shared->Serial == shared->SeenSerial)
            {
                // An unchanged scene still rendered this frame with the same transforms.
                motionFrames.Reused(shared->Frame.FrameIndex);
                return;
            }
            try
            {
                const bool firstBuild = !device;
                const auto initStart = firstBuild ? GetTickCount64() : 0;
                if (firstBuild)
                {
                    if (!Init(adapter, direct))
                    {
                        shared->Result = Protocol::Status::Unsupported;
                        log("DXR scene: adapter does not provide DXR 1.1");
                        return;
                    }
                }
                // Order both resets and builds after the last consumer. The host
                // can replace its shared fence as soon as the queues are drained.
                if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE && waitBefore && waitBeforeValue)
                    Check(queue->Wait(waitBefore, waitBeforeValue), "could not wait for scene consumers");
                if (!firstBuild && sceneEpoch != shared->Frame.SceneEpoch)
                    ResetSceneContents(log,releaseHeadroom);
                sceneEpoch = shared->Frame.SceneEpoch;
                const auto buildStart = firstBuild ? GetTickCount64() : 0;
                LARGE_INTEGER begin{}, end{};
                if (firstBuild) log("DXR opacity maps: %s",hardwareOpacity ? "hardware + shader" : "shader");
                const auto oldWait=waitTicks, oldMeta=metaBytes, oldInstances=instanceBytes;
                const auto oldRebuild=rebuilt, oldUpdate=updated, oldSkip=skipped;
                QueryPerformanceCounter(&begin);
                traceWriter=(shared->Frame.Flags & Protocol::ReflectionFlags::Profile) ? log : nullptr;
                const bool profileScene = (shared->Frame.Flags & Protocol::ReflectionFlags::Profile) &&
                    (shared->Frame.Fx.Debug==21u || shared->Frame.Fx.Debug==22u);
                UpdateGroups changedGroups{};
                const auto oldRefits = updatedPoses, oldReuses = reusedPoses;
                BuildStages stages{};
                const auto built = Build(warmingUp,stages,profileScene ? &changedGroups : nullptr,releaseHeadroom);
                freshBottoms = built;
                poseRefits = updatedPoses-oldRefits;
                poseReuse = reusedPoses-oldReuses;
                QueryPerformanceCounter(&end);
                detail.tlas=unsigned(rebuilt!=oldRebuild) | (unsigned(updated!=oldUpdate)<<1) | (unsigned(skipped!=oldSkip)<<2);
                if (DetailEnabled())
                {
                    LARGE_INTEGER hz{};
                    if (QueryPerformanceFrequency(&hz))
                        detail.control.buildMs=float((end.QuadPart-begin.QuadPart)*1000.0/hz.QuadPart);
                }
                if (profileScene)
                {
                    LARGE_INTEGER frequency{};
                    if (QueryPerformanceFrequency(&frequency))
                    {
                        const double ms=1000.0/frequency.QuadPart;
                        log("DX12 build_frame=%u epoch=%u serial=%u build_ms=%.6f allocator_wait_ms=%.6f submitted=%u dynamic_prefix=%u placed=%u shadow_instances=%u meshes_built=%u rejected=%u geometry_bytes=%u texture_bytes=%u metadata_bytes=%llu instance_bytes=%llu tlas_rebuild=%u tlas_update=%u tlas_skip=%u tlas_capacity=%u detail_pages=%u detail_source=%u detail_shown=%u held_covers=%u prefix_reject=%u",
                            shared->Frame.FrameIndex,sceneEpoch,shared->Serial,(end.QuadPart-begin.QuadPart)*ms,(waitTicks-oldWait)*ms,
                            shared->InstanceCount,shared->DynamicCount,placedInstances,shadowCount,built,rejectedMeshes,
                            shared->GeometryBytes,shared->TextureBytes,static_cast<unsigned long long>(metaBytes-oldMeta),
                            static_cast<unsigned long long>(instanceBytes-oldInstances),rebuilt-oldRebuild,updated-oldUpdate,skipped-oldSkip,
                            tlasPoolSize,detail.active,detail.original,detail.triangles,detail.held,staticReject);
                        std::string groups;
                        static constexpr const char* names[]={"architecture","prop","rigid","skinned","other"};
                        for (unsigned i=0;i<changedGroups.size();++i)
                        {
                            const auto& g=changedGroups[i];
                            const std::string key=" "+std::string(names[i]);
                            groups+=key+"_processed="+std::to_string(g.instances)+key+"_moving="+std::to_string(g.moving)+
                                key+"_processed_triangles="+std::to_string(g.triangles)+key+"_pages="+std::to_string(g.pages)+
                                key+"_dirty="+std::to_string(g.dirty)+key+"_stationary="+std::to_string(g.stationary);
                        }
                        log("DX12 group_frame=%u epoch=%u serial=%u build_start=%lld build_end=%lld%s",
                            shared->Frame.FrameIndex,sceneEpoch,shared->Serial,begin.QuadPart,end.QuadPart,groups.c_str());
                    }
                }
                if (detail.stream && DetailEnabled() &&
                    (buildTick%60u==0 || profileScene))
                {
                    log("Geometry hold: %u static covers, prefix rejection flags %u, canonical keys %u",
                        detail.held,staticReject,unsigned(canonicalDetail));
                    log("Geometry pages: %u visible, %u waiting, %zu resident, %.1f MiB, %llu generated, %llu from disk, "
                        "%u deferred objects, %u tickets, LOD 0/1/2 %u/%u/%u, triangles %u -> %u, %u pages >=1 mm, peak %.3f mm",
                        detail.active,detail.waiting,detail.pages.size(),detail.bytes/1048576.0,
                        detail.stream->generated.load(),detail.stream->diskHits.load(),detail.deferred,detail.tickets,
                        detail.levels[0],detail.levels[1],detail.levels[2],detail.original,detail.triangles,
                        detail.shifted,detail.peak*1000.f);
                    const auto& d=detail.distribution;
                    log("DX12 lod_frame=%u epoch=%u serial=%u error_scale=%.3f page_bytes=%llu page_budget=%llu occluded=%u outside=%u "
                        "shared_blas=%u cached_blas=%u coarse_half=%u coarse_quarter=%u coarse_tenth=%u fallback=%u rejected=%u "
                        "hold=%u candidates=%u ranked=%u requests=%u builds=%u tickets=%u waiting=%u "
                        "coarse_candidates=%u coarse_ranked=%u coarse_requests=%u coarse_builds=%u coarse_tickets=%u "
                        "layout_limit=%u source_limit=%u layout_wait=%u source_failed=%u admission_limit=%u "
                        "request_limit=%u ticket_limit=%u worker_limit=%u memory_limit=%u build_limit=%u fence_wait=%u "
                        "failed_page=%u deviation=%u exhausted=%u evicted=%u expired=%u reclaim_bytes=%llu",
                        shared->Frame.FrameIndex,sceneEpoch,shared->Serial,detail.control.scale,detail.bytes,detail.budget,
                        d.occluded,d.outside,d.shared,d.cached,detail.levels[3],detail.levels[4],detail.levels[5],d.fallbacks,d.rejected,
                        d.heldScan,d.candidates,d.ranked,d.requests,d.builds,detail.tickets,detail.waiting,
                        d.coarseCandidates,d.coarseRanked,d.coarseRequests,d.coarseBuilds,detail.coarseTickets,
                        d.layoutLimit,d.sourceLimit,d.layoutWait,d.sourceFailed,d.admissionLimit,
                        d.requestLimit,d.ticketLimit,d.workerLimit,d.memoryLimit,d.buildLimit,d.fenceWait,
                        d.failedPage,d.deviation,d.exhausted,detail.evicted,detail.expired,detail.reclaim);
                    log("Geometry selection frame %u tick %u: candidates %u, ranked %u, requests %u, builds %u, reduced page targets %u, LOD triangles %u/%u/%u",
                        shared->Frame.FrameIndex,unsigned(buildTick),d.candidates,d.ranked,d.requests,d.builds,d.reduced,d.lod[0],d.lod[1],d.lod[2]);
                    log("Geometry feedback (objects: source -> shown triangles): camera %u: %u -> %u, specular %u: %u -> %u, indirect %u: %u -> %u, shadow %u: %u -> %u, no hit %u: %u -> %u",
                        d.objects[4],d.source[4],d.shown[4],d.objects[3],d.source[3],d.shown[3],d.objects[2],d.source[2],d.shown[2],
                        d.objects[1],d.source[1],d.shown[1],d.objects[0],d.source[0],d.shown[0]);
                    const auto& a=d.materialIn;
                    const auto& b=d.materialOut;
                    log("Geometry materials (source -> shown triangles): coat %u -> %u, metal %u -> %u, masonry %u -> %u, pavement %u -> %u, fabric %u -> %u, plastic %u -> %u, other architecture %u -> %u, other %u -> %u",
                        a[0],b[0],a[1],b[1],a[2],b[2],a[3],b[3],a[4],b[4],a[5],b[5],a[6],b[6],a[7],b[7]);
                }
                const unsigned paths = unsigned(gpuLists) | (shadowCount ? 2u : 0u);
                if (paths != lastSubsetPaths)
                {
                    lastSubsetPaths = paths;
                    log("DXR scene submitted: GPU gather %u, shadow instances %u, frame %u",
                        unsigned(gpuLists), shadowCount, shared->Frame.FrameIndex);
                }
                const uint64_t elapsed = end.QuadPart - begin.QuadPart;
                buildTicks += elapsed;
                if (!buildCount || elapsed > maxBuildTicks)
                {
                    maxBuildTicks = elapsed;
                    stages.begin = begin;
                    stages.end = end;
                    stages.wait = waitTicks - oldWait;
                    stages.frame = shared->Frame.FrameIndex;
                    stages.textureBytes = shared->TextureBytes;
                    stages.meshes = built;
                    stages.refits = poseRefits;
                    slowest = stages;
                }
                if (shared->TextureBytes)
                {
                    const auto& t = stages.texture;
                    ++textureBatches;
                    workerBatches += t.background;
                    streaming.created += t.created;
                    streaming.hits += t.hits;
                    streaming.paged += t.paged;
                    streaming.fallback += t.fallback;
                    streaming.prepare += t.prepare;
                    streaming.join += t.join;
                    streaming.copy += t.copy;
                    streaming.create += t.create;
                }
                ++buildCount;
                const auto now = GetTickCount64();
                ReportMemory(log,now);
                if (firstBuild)
                    log("DXR scene startup CPU: allocate scene resources %llu ms, prepare and submit first build %llu ms (%u new meshes, %u KiB geometry, %u KiB textures)",
                        buildStart - initStart, GetTickCount64() - buildStart, built, shared->GeometryBytes / 1024, shared->TextureBytes / 1024);
                shared->SeenSerial = shared->Serial;
                shared->Result = Protocol::Status::Ready;
                if (now >= nextLog)
                {
                    nextLog = now + 3000;
                    if (hardwareOpacity)
                        log("DXR uniform opacity maps: %zu resident meshes",size_t(std::count_if(bottoms.begin(),bottoms.end(),
                            [](const auto& pair){ return pair.second.opacitySlot!=0; })));
                    const auto smoothCount = std::count_if(residentMeta.begin(),residentMeta.begin()+placedInstances,
                        [](const auto& meta) { return meta.normalOffset != 0; });
                    log("DXR coverage serial %u: %u/%u placed, %u with vertex normals",
                        shared->Serial,placedInstances,shared->InstanceCount,uint32_t(smoothCount));
                    log("DXR scene: %u/%u placed instances (%u storefronts, %u emissive, %zu sign guides), %u resident meshes (%u new, %u rejected), %u textures (%.1f MiB payload), %.1f/%u MiB of geometry (%.1f MiB storefronts), %u instances skipped by budget",
                        shared->BuiltInstances, shared->InstanceCount, placedStorefronts, placedEmissive, signs.size(), shared->ResidentMeshes, built, rejectedMeshes,
                        textures.count, textures.payload / 1048576.0,
                        residentBytes / 1048576.0, blasBudgetMiB, residentStorefrontBytes / 1048576.0, shared->SkippedByBudget);
                }
            }
            catch (const std::exception& failure)
            {
                residentMeta.clear();
                lastTransforms.clear();
                descriptorMeshes.BeginPacket(0);
                shared->Result = Protocol::Status::Failed;
                log("DXR scene: %s", failure.what());
                if (device)
                    log("DXR scene failure: frame %u epoch %u serial %u slot %u packet fence %llu, scene fence %llu, last observed completion %llu, device 0x%08X",
                        shared->Frame.FrameIndex, shared->Frame.SceneEpoch, shared->Serial, packetIndex, packetDone, fenceValue, lastObservedCompletion,
                        unsigned(device->GetDeviceRemovedReason()));
                for (const auto& t : buildTrace)
                    if (t.signal)
                        log("DXR scene submission: frame %u epoch %u serial %u signal %llu, BLAS new %u refit %u, "
                            "instances %u main %u (%s), panes %u emitters %u shadows %u, gather mask 0x%X",
                            t.frame, t.epoch, t.serial, t.signal, t.added, t.poses, t.placed, t.main,
                            t.mainAction, t.panes, t.emitters, t.shadows, t.gather);
            }
        }

        bool HasTop() const
        {
            return shared && shared->Result == Protocol::Status::Ready &&
                top != nullptr && placedInstances > 0 && normalBuffer != nullptr && metaBuffer != nullptr && texturePool != nullptr;
        }
        ID3D12Fence* Fence() const { return fence.Get(); }
        uint64_t SubmittedFence() const { return fenceValue; }
        bool NeedsReleaseBudget(bool motionOnly = false) const
        {
            return (!motionOnly && AttributePlan::NearLimit(normalCapacityBytes,normalWords)) ||
                (releaseJob && retired.size() >= RetiredBatch::MinAsyncCount && !ReleaseBusy()) ||
                (!pressure && meshPool.NeedsBudget(retired));
        }
        bool Unavailable() const
        {
            return shared && (shared->Result == Protocol::Status::Unsupported || shared->Result == Protocol::Status::Failed);
        }

        // For permanent removal after the host has drained both render
        // queues. The detail queue belongs to this scene.
        bool RetireAfterDrain(LogFunction log, uint64_t headroom)
        {
            if (!fence || fence->GetCompletedValue() != fenceValue) return false;
            detail.batch.Drain();
            return DeferDrainedScene(log,headroom);
        }

        void WriteBlasStats(std::FILE* out)
        {
            uint64_t compactBytes = 0;
            if (frameCompactCount)
            {
                WaitForSceneFence(fenceValue);
                if (fence->GetCompletedValue() != fenceValue)
                    throw std::runtime_error("incomplete BLAS size query");
                void* mapped = nullptr;
                D3D12_RANGE range{0,frameCompactCount*sizeof(uint64_t)};
                Check(compactInfoReadback->Map(0,&range,&mapped),"cannot read BLAS size queries");
                const auto* sizes = static_cast<const uint64_t*>(mapped);
                unsigned valid = 0;
                for (uint32_t i=0;i<frameCompactCount;++i)
                {
                    valid += sizes[i]!=0;
                    compactBytes += sizes[i];
                }
                D3D12_RANGE noWrites{};
                compactInfoReadback->Unmap(0,&noWrites);
                if (valid!=frameCompactCount) throw std::runtime_error("invalid BLAS size query");
            }
            unsigned dynamic=0,opaque=0,cutout=0;
            for (const auto& pair:bottoms)
            {
                const auto& b = pair.second;
                dynamic += b.dynamic;
                cutout += b.cutout;
                opaque += !b.cutout && !(b.sourceFlags & Protocol::GeometryFlags::Emissive);
            }
            std::fprintf(out,"%u,%u,%u,%u,%zu,%u,%u,%u,%llu,%llu,%u,%u,%u,%u,%llu,%llu\n",
                shared->Frame.FrameIndex,freshBottoms,poseRefits,poseReuse,bottoms.size(),dynamic,opaque,cutout,
                residentBytes,textures.payload,detail.tlas&1u,(detail.tlas>>1u)&1u,(detail.tlas>>2u)&1u,
                frameCompactCount,queriedBytes,compactBytes);
        }

        struct GeometryStats
        {
            float buildMs,scale;
            uint64_t bytes,budget;
            unsigned placed,active,source,shown,occluded,outside,shared,cached,builds,waiting,deferred,rejected;
            unsigned halfCount,quarterCount,tenthCount;
            unsigned tlas;
        };
        GeometryStats GeometryTimings() const
        {
            const auto& d=detail.distribution;
            return {detail.control.buildMs,detail.control.scale,detail.bytes,detail.budget,
                placedInstances,detail.active,detail.original,detail.triangles,d.occluded,d.outside,
                d.shared,d.cached,d.builds,detail.waiting,detail.deferred,d.rejected,
                detail.levels[3],detail.levels[4],detail.levels[5],detail.tlas};
        }

        // Called only during a frozen offline inspection. Keep placement
        // indices in producer order even when the TLAS is compacted.
        void InspectGeometry(std::FILE* out) const
        {
            std::fprintf(out,"index,mesh,owner,flags,dynamic,camera,x,y,z,source_triangles,source_bytes,channels,texture,"
                "visibility,hit_priority,shown_triangles,cover_bytes,pages0,pages1,pages2,half,quarter,tenth,"
                "resident0,resident1,resident2,resident_half,resident_quarter,resident_tenth,pending,max_error_m\n");
            auto it=detail.layout.begin();
            for (unsigned i=0;i<shared->InstanceCount;++i)
            {
                const auto& item=shared->Instances[i];
                auto base=bottoms.find(item.Id);
                unsigned count[6]{},resident[6]{},pending=0,triangles=0,priority=0;
                uint64_t bytes=0;
                float error=0;
                if (auto asset=detail.assets.find(item.Id);asset!=detail.assets.end())
                {
                    const auto& slots=asset->second.slots;
                    for (size_t p=0;p<slots.size();++p)
                        for (unsigned j=0;j<3;++j)
                        {
                            const auto& v=slots[p].variants[j];
                            pending+=v.pending!=nullptr;
                            resident[(p+1==slots.size()?3:0)+j]+=detail.pages.contains(v.id);
                        }
                }
                while (it!=detail.layout.end() && it->first==i)
                {
                    const auto& page=detail.pages.at(it++->second);
                    ++count[page.detailLevel];
                    triangles+=page.indices/3;
                    bytes+=page.bytes;
                    error=(std::max)(error,page.deviation*Protocol::Detail::Scale(item));
                    priority=(std::max)(priority,detail.feedback.Priority(page.triangleOffset));
                }
                const auto visibility=detail.feedback.Hidden(unsigned(Protocol::Detail::Placement(item)&16383u));
                const auto* b=base==bottoms.end()?nullptr:&base->second;
                if (!triangles && b && !item.ResidencyOnly())
                {
                    triangles=b->indices/3;
                    priority=detail.feedback.Priority(b->triangleOffset);
                }
                std::fprintf(out,"%u,%016llx,%u,%u,%u,%u,%.6f,%.6f,%.6f,%u,%llu,%u,%u,%s,%u,%u,%llu",
                    i,static_cast<unsigned long long>(item.Id),item.Owner,item.Flags,unsigned(i<shared->DynamicCount),
                    unsigned(item.CameraVisible()),item.Transform[0][3],item.Transform[1][3],item.Transform[2][3],
                    b?b->indices/3:0u,b?b->bytes:0ull,b?b->sourceFlags:0u,item.DiffuseTextureSlot,
                    visibility==2?"outside":visibility==1?"occluded":"visible_or_unknown",priority,triangles,bytes);
                for (auto v:count) std::fprintf(out,",%u",v);
                for (auto v:resident) std::fprintf(out,",%u",v);
                std::fprintf(out,",%u,%.7f\n",pending,error);
            }
        }

        // The host can rotate packets while the resident scene stays alive.
        // Never keep a borrowed frame across a rejected or unpublished update.
        void DetachFrame()
        {
            shared = nullptr;
            sceneInput = nullptr;
        }

        void MarkFailed()
        {
            if (shared) shared->Result = Protocol::Status::Failed;
        }
        ID3D12Device5* Device5() const { return device.Get(); }
        ID3D12Resource* Top() const { return top.Get(); }
        ID3D12Resource* ShadowTop() const { return shadowCount ? shadowTop.Get() : Top(); }
        ID3D12Resource* PaneTop() const { return subsetCounts[0] ? subsets[0].Get() : Top(); }
        ID3D12Resource* EmitterTop() const { return subsetCounts[1] ? subsets[1].Get() : Top(); }
        void ReadDetailFeedback(const void* data,uint32_t frame) const
        {
            std::memcpy(&detail.feedback,data,sizeof(detail.feedback));
            detail.feedbackFrame=frame;
        }
        void DetailTiming(float gpuMs,float target) const
        {
            detail.control.gpuRatio=target>0.f?gpuMs/target:0.f;
        }
        void SetDetailScale(float scale)
        {
            if (detail.control.fixed!=scale)
            {
                detail.control.fixed=scale;
                detail.stable.clear();
            }
        }
        void DetailViewport(UINT height) const { detail.halfHeight=0.5f*float(height); }
        bool DetailEnabled() const { return (sceneEpoch & Protocol::DetailEpoch)!=0; }
        // A primary-only exclusion (for example a first-person head) must
        // remain visible to reflected rays.
        bool DetailReflections() const { return detail.active && !detail.hidden; }
        ID3D12Resource* SurfaceNormals() const { return normalBuffer.Get(); }
        uint32_t SurfaceNormalWords() const { return normalWords; }
        ID3D12Resource* SurfaceUvs() const { return normalBuffer.Get(); }
        uint32_t SurfaceUvWords() const { return normalWords; }
        ID3D12Resource* InstanceMetaBuffer() const { return metaBuffer.Get(); }
        ID3D12Resource* BillboardBuffer() const { return billboardBuffer.Get(); }
        uint32_t CopyBillboards(void* dest) const
        {
            if (!shared || !billboardBuffer) return 0;
            return RenderScene::CopyCameraEffects(dest,*shared,[this](uint32_t slot)
            {
                return textures.Find(slot) != 0;
            });
        }
        const Protocol::Billboard* Billboards(uint32_t& count) const
        {
            count = shared ? shared->BillboardCount : 0u;
            return shared ? shared->Billboards : nullptr;
        }
        bool HasTexture(uint32_t slot) const { return textures.Find(slot) != 0; }
        ID3D12Resource* BindlessTexture(uint32_t i) const { return i < Protocol::MaxBindlessTextures && bindlessTextures[i] ? bindlessTextures[i]->resource.Get() : nullptr; }
        DXGI_FORMAT BindlessFormat(uint32_t i) const { return i < Protocol::MaxBindlessTextures ? bindlessFormats[i] : DXGI_FORMAT_R8G8B8A8_UNORM; }
        const TextureDescriptorVersions& BindlessVersions() const { return bindlessVersions; }
        uint32_t PlacedInstances() const { return placedInstances; }
        // Conservative lower bounds on view depth, including clipped boxes.
        bool ProjectGlass(float (&depth)[36][64]) const
        {
            if (glassBounds[0].size() + glassBounds[1].size() != placedStorefronts) return false;
            for (auto& row : depth) std::fill_n(row, 64, 1e20f);
            for (const auto& batch : glassBounds)
                for (const auto& box : batch)
                    if (!box.Project(shared->Frame.WorldToClip,Protocol::StorefrontRange+1.f,depth))
                        return false;
            return true;
        }

        const EmissionControls& ControlledEmitters() const { return emissionControls; }
        const std::vector<Protocol::Instance>& MovingInstances() const { return lastTransforms; }

        // Ray reuse samples the height grid every three metres. Expand by
        // half that interval so small moving objects cannot fall between taps.
        void MovingHeights(const float* eye, float (&heights)[32][32]) const
        {
            for (auto& row : heights) std::fill_n(row,32,-65504.f);
            for (size_t i = 0; i < lastTransforms.size(); ++i)
            {
                // A displaced cover replaces its parent. Looking up its page
                // ID in the base pool would miss traffic on the reflected ray.
                const auto* bounds = descriptorMeshes.MovingBounds(i,lastTransforms[i].Transform);
                if (!bounds) continue;
                const auto& box = *bounds;
                if (!box.valid)
                {
                    for (auto& row : heights) std::fill_n(row,32,65504.f);
                    return;
                }
                const auto cell = [&](int axis, float p) {
                    return int(std::clamp(std::floor(16.f+(p-eye[axis])*0.25f),-1.f,32.f));
                };
                int x0 = (std::max)(0,cell(0,box.lo[0]-1.5f));
                int x1 = (std::min)(31,cell(0,box.hi[0]+1.5f));
                int y0 = (std::max)(0,cell(1,box.lo[1]-1.5f));
                int y1 = (std::min)(31,cell(1,box.hi[1]+1.5f));
                for (int j=y0; j<=y1; ++j)
                    for (int i=x0; i<=x1; ++i)
                        heights[j][i] = (std::max)(heights[j][i],box.hi[2]);
            }
        }

        void Receivers(DxrReflections::ReceiverVolume& volume,const float* eye) const
        {
            volume.Begin(eye);
            if (!fixedReceivers.valid || std::memcmp(volume.origin,fixedReceivers.origin,sizeof(volume.origin)))
            {
                fixedReceivers=volume;
                for (const auto& box:footprints) fixedReceivers.Add(box.lo,box.hi);
            }
            volume=fixedReceivers;
            for (size_t i = 0; i < lastTransforms.size(); ++i)
            {
                if (lastTransforms[i].ResidencyOnly()) continue;
                const auto* box = descriptorMeshes.MovingBounds(i,lastTransforms[i].Transform);
                if (!box || !box->valid) { volume.valid=false; return; }
                volume.Add(box->lo,box->hi);
            }
        }

        const DxrReflections::StaticCasterCells& StaticKeys(const float* origin, bool probes) const
        {
            if (!gridCached || (probes && !gridHasProbes) || std::memcmp(gridXY,origin,sizeof(gridXY)))
            {
                std::memcpy(gridXY,origin,sizeof(gridXY));
                staticCells = {};
                for (const auto& box : footprints)
                {
                    const float left = box.lo[0]-origin[0], bottom = box.lo[1]-origin[1];
                    const float right = box.hi[0]-origin[0], top = box.hi[1]-origin[1];
                    DxrReflections::AddCasterCells(staticCells.lighting,left,bottom,right,top,box.keys.lighting);
                    if (probes)
                        DxrReflections::AddCasterCells<true>(staticCells.geometry,left,bottom,right,top,box.keys.geometry);
                }
                gridHasProbes = probes;
                gridCached = true;
            }
            return staticCells;
        }

        // Quantize world transforms independently of the camera grid. Addition
        // keeps the cell key stable when the adapter only reorders instances.
        void HashCasters(const float* origin, uint32_t (&keys)[256], Protocol::IrradianceGrid* local, bool trackBounds) const
        {
            for (size_t index = 0; index < lastTransforms.size(); ++index)
            {
                const auto& inst = lastTransforms[index];
                // Missing and upload-only rows have no TLAS descriptor. Their
                // first resident packet must change the lighting revision.
                const auto* box = descriptorMeshes.MovingBounds(index,inst.Transform);
                if (!box) continue;
                const float u = inst.Transform[0][3] - origin[0], v = inst.Transform[1][3] - origin[1];
                const float left = box->valid ? box->lo[0]-origin[0] : u;
                const float bottom = box->valid ? box->lo[1]-origin[1] : v;
                const float right = box->valid ? box->hi[0]-origin[0] : u;
                const float top = box->valid ? box->hi[1]-origin[1] : v;
                constexpr float reach = DxrReflections::DiffuseHistoryReach;
                const bool nearby = right >= -reach && top >= -reach && left < 384.f+reach && bottom < 384.f+reach;
                if (!nearby && !(local && trackBounds)) continue;
                const uint32_t hash = DxrReflections::CasterTextureKey(DxrReflections::MovingCasterKey(inst),inst,
                    [&](uint32_t texture) { return coverage[texture].version; });
                if (local && trackBounds)
                    local->AddCaster(left,bottom,right,top,hash,descriptorMeshes.Moving(index)->refitFrame);
                else if (local) local->Add(u,v,hash);
                if (nearby) DxrReflections::AddCasterCells(keys,left,bottom,right,top,hash);
            }
        }

        // Sampling guides only. The ray query evaluates the actual textured triangles.
        struct EmitterTriangle
        {
            float p[3], u[3], v[3]; // vertex and two edges
            float Area() const
            {
                const float x = u[1]*v[2] - u[2]*v[1], y = u[2]*v[0] - u[0]*v[2], z = u[0]*v[1] - u[1]*v[0];
                return 0.5f * std::sqrt(x*x + y*y + z*z);
            }
        };
        struct SignBounds
        {
            float center[3], radius;
            float extent[3], strength;
            uint32_t draw, texture;
            size_t firstTriangle, triangleCount;
            bool night;
        };
        // Pane, emitter and decal 16x16 grids. Each word covers 32 vertical slices. A ray
        // leaving the grid always uses the ordinary hardware query.
        struct VisibilityGrid
        {
            float origin[3];
            uint32_t uncertain;
            uint32_t columns[3][256];
        };
        // The last plane occupies the fourth component of the ticker table.
        static constexpr size_t VisibilityBytes = offsetof(VisibilityGrid, columns) + 2 * 256 * sizeof(uint32_t);
        static_assert(VisibilityBytes == 2064 && sizeof(VisibilityGrid) == 3088);

        void FillVisibility(VisibilityGrid& grid, const float* eye) const
        {
            float origin[3];
            for (int k = 0; k < 3; ++k)
                origin[k] = std::floor(eye[k] / 8.f) * 8.f - (k == 2 ? 64.f : 128.f);
            auto addBoxes = [&](const auto& boxes)
            {
                for (const auto& box : boxes)
                {
                    // Track presence even for boxes entirely outside the grid.
                    grid.uncertain |= 256u << box.kind;
                    if (!box.valid)
                    {
                        grid.uncertain |= 1u << box.kind;
                        continue;
                    }
                    int lo[3], hi[3];
                    for (int k = 0; k < 3; ++k)
                    {
                        const float step = k == 2 ? 4.f : 16.f;
                        const float count = k == 2 ? 32.f : 16.f;
                        lo[k] = int(std::clamp(std::floor((box.lo[k]-grid.origin[k])/step),0.f,count));
                        hi[k] = int(std::clamp(std::floor((box.hi[k]-grid.origin[k])/step),-1.f,count-1.f));
                    }
                    if (lo[2] > hi[2]) continue;
                    const auto bits = (~0u << lo[2]) & (~0u >> (31-hi[2]));
                    for (int y = lo[1]; y <= hi[1]; ++y)
                        for (int x = lo[0]; x <= hi[0]; ++x)
                            grid.columns[box.kind][16*y+x] |= bits;
                }
            };
            const bool cache = !(shared->Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::StaticVisibility);
            if (cache && staticGridValid && std::memcmp(origin, staticGrid.origin, sizeof(origin)) == 0)
            {
                grid = staticGrid;
                ++visibilityHits;
            }
            else
            {
                grid = {};
                std::memcpy(grid.origin, origin, sizeof(origin));
                addBoxes(queryBoxes[0]);
                if (cache)
                {
                    staticGrid = grid;
                    staticGridValid = true;
                }
                ++visibilityBuilds;
            }
            // Never merge moving objects or their uncertainty flags into the saved grid.
            addBoxes(queryBoxes[1]);
        }

        const std::vector<SignBounds>& Signs() const { return signs; }

        const std::vector<EmitterTriangle>& EmitterTriangles() const { return emitters; }
        uint64_t EmitterRevision() const { return emitterRevision; }
        const Protocol::EmissiveDraw* Emission() const { return shared->Emission; }
        struct Reflector { float Transform[3][4]; };
        const auto& Reflectors() const { return reflectors; }
        bool HasMedia() const { return media[0] || media[1]; }
        bool HasCurrentMotion(uint32_t frame) const { return motionFrames.Current(frame); }
        bool HasLodTransitions() const { return lodTransitions[0] || lodTransitions[1]; }
        bool HasStorefronts() const { return placedStorefronts != 0 && shared && shared->Result == Protocol::Status::Ready; }
        bool HasEmissive() const { return placedEmissive != 0 && shared && shared->Result == Protocol::Status::Ready; }
        ID3D12Resource* SurfaceDetails() const { return atlasTexture.Get(); }
        ID3D12Resource* TexturePool() const { return texturePool.Get(); }
        uint32_t TexturePoolWords() const { return static_cast<uint32_t>(TextureTableBytes / 4); }
        uint32_t RasterDisabled() const { return shared->RasterDisabled; }
        Protocol::ScreenSubmission RecordedEffects(uint32_t gpuUs, uint32_t activeFlags, bool localPass) const
        {
            return {shared, shared->FrameSerial, gpuUs, activeFlags, localPass};
        }
        float WaterEyeHeight() const { return shared ? shared->WaterMap.eyeHeight : 0.f; }
        const Protocol::FrameData* Frame() const
        {
            return shared && shared->Signature == Protocol::Magic ? &shared->Frame : nullptr;
        }

    private:
        const bool stableTopSupported;
        std::future<void>* const releaseJob; // optional slot owned by the renderer

        std::vector<QueryBox> queryBoxes[2]; // static tail and moving prefix
        mutable VisibilityGrid staticGrid{};
        struct Footprint { float lo[3], hi[3]; DxrReflections::StaticCasterKeys keys; };
        mutable DxrReflections::ReceiverVolume fixedReceivers{};
        std::vector<Footprint> footprints;
        bool canonicalDetail = false;
        struct GroupUpdates { uint32_t instances{},moving{},triangles{},pages{},dirty{},stationary{}; };
        using UpdateGroups = std::array<GroupUpdates,5>;
        uint32_t staticReject = 0;
        // Rebuild static metadata when a referenced texture is replaced,
        // including a failed upload or recovery of an auxiliary map.
        std::bitset<Protocol::MaxTextureSlots> staticTextures;
        bool staticTexturesChanged = false;
        mutable bool gridCached = false, gridHasProbes = false;
        mutable float gridXY[2]{};
        mutable DxrReflections::StaticCasterCells staticCells{};
        mutable bool staticGridValid = false;
        mutable unsigned visibilityHits = 0, visibilityBuilds = 0;
        std::vector<GlassBounds> glassBounds[2]; // fixed tail, refreshed prefix
        std::vector<SignBounds> signs;
        std::vector<EmitterTriangle> emitters;
        uint64_t emitterRevision = 0;
        struct EmitterInput
        {
            uint64_t id;
            float transform[3][4];
            bool triangles;
            bool operator==(const EmitterInput&) const = default;
        };
        std::vector<EmitterInput> emitterInputs;
        unsigned emitterRebuilds = 0, emitterHits = 0;
        // Committed bind and posed buffers keep their addresses for all
        // skinning dispatches and refits of the same dynamic mesh.
        struct SkinAddresses
        {
            D3D12_GPU_VIRTUAL_ADDRESS bind, posed;
        };
        struct Bottom : PoseState
        {
            float bounds[2][3]{};
            ComPtr<ID3D12Resource> result;
            D3D12_GPU_VIRTUAL_ADDRESS address = 0;
            uint64_t bytes;
            uint32_t sourceFlags = 0, requestedAt = 0;
            uint64_t availableAfter = 0;
            bool flatDetail = false;
            unsigned detailLevel = 0;
            uint64_t pageKey = 0;
            float deviation = 0;
            uint32_t unusedSince = 0;
            uint32_t instanceMasks = 0; // conservative union for in-place BLAS updates
            std::vector<uint32_t> normals; // Static faces only. Skinning writes posed faces directly on the GPU.
            std::vector<uint32_t> uvs; // UV triples followed by optional colors and tangent frames
            bool colors = false, tangents = false;
            uint32_t smoothOffset = 0;
            // dxrskin.hlsl writes faces, optional corners and tangent pairs contiguously.
            static constexpr uint32_t Corners = 1u, TangentPairs = 2u, PoseDelta = 4u, Refit = 8u, UnitUV = 16u;
            uint32_t refitFrame = 0, poseIndices = 0;
            uint32_t poseFlags = 0;
            static uint32_t PoseWords(uint32_t flags, uint32_t count, uint32_t vertexCount)
            {
                return count/3u + ((flags & Corners) ? count : 0u) +
                    ((flags & TangentPairs) ? count/3u*2u : 0u) +
                    ((flags & PoseDelta) ? vertexCount*2u : 0u);
            }
            uint32_t NormalWords() const { return PoseWords(poseFlags, indices, vertices); }
            uint32_t Words() const { return NormalWords() + uint32_t(uvs.size()); }
            uint32_t triangleOffset = 0, blockerOffset = 0, rasterOffset = 0;
            bool dynamic = false;
            bool LocalBounds(float (&out)[2][3]) const
            {
                if (dynamic) return LocalPoseBounds(bounds,out);
                std::memcpy(out,bounds,sizeof(bounds));
                return true;
            }
            bool cutout = false;
            uint32_t opacitySlot = 0, opacityVersion = 0;
            bool emissive = false;
            bool storefront = false;
            uint32_t vertices = 0;
            uint32_t indices = 0;
            std::vector<EmitterTriangle> emitters;
            SkinAddresses skin{};
            ComPtr<ID3D12Resource> vertexBuffer;
            D3D12_RESOURCE_STATES vertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> indexBuffer;
            ComPtr<ID3D12Resource> staticGeom;
            uint64_t staticIndexOffset = 0;
            bool rigidOpaque = false;
            uint64_t updateScratchBytes = 0;
        };
        Protocol::Packet* shared = nullptr;
        ComPtr<ID3D12Device5> device;
        ID3D12CommandQueue* queue = nullptr;
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList4> list;
        ComPtr<ID3D12Fence> fence;
        HANDLE event = nullptr;
        uint64_t fenceValue = 0, lastObservedCompletion = 0;
        uint64_t nextLog = 0;
        uint64_t residentBytes = 0;
        uint64_t residentStorefrontBytes = 0;
        uint32_t blasBudgetMiB = Protocol::DefaultBlasBudgetMiB;
        uint32_t sceneEpoch = 0;
        uint32_t placedInstances = 0;
        uint32_t tlasPoolSize = 0;
        uint32_t placedStorefronts = 0;
        uint32_t placedEmissive = 0;
        uint32_t rejectedMeshes = 0;
        uint32_t normalWords = 0;
        std::unordered_map<uint64_t, Bottom> bottoms;
        PosePlan<Bottom> poses;
        DescriptorMeshes<Bottom> descriptorMeshes;
        StaticMeshCache<Bottom> staticMeshes;
        EmissionControls emissionControls;
        struct MeshUpload
        {
            Protocol::Geometry mesh;
            const uint8_t* data;
            const uint8_t* palette = nullptr;
        };
#include "dxrdetail.inl"
        std::vector<MeshUpload> meshUploads;
        std::vector<Protocol::TextureUpload> textureUploads;
        std::vector<Bottom*> updatedBottoms;
        TextureResidency textures;
        struct Coverage { uint32_t words[4]{}, version=0; };
        std::vector<Coverage> coverage=std::vector<Coverage>(Protocol::MaxTextureSlots);
        bool hardwareOpacity=false;
        std::unordered_map<uint64_t,uint32_t> opacitySlots;
        uint32_t failedTextureUploads = 0;
        ComPtr<ID3D12Resource> atlasTexture;
        uint64_t atlasBytes = 0;
        std::vector<ComPtr<ID3D12Resource>> staging;
        struct RetiredResource
        {
            ComPtr<ID3D12Resource> resource;
            uint64_t readyFence, bytes;
            MeshBuffer kind = MeshBuffer::None;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        };
        std::vector<RetiredResource> retired;
        MeshBufferPool<RetiredResource> meshPool;
        uint32_t meshPoolHits = 0, meshPoolMisses = 0, scratchWraps = 0, scratchBuilds = 0;
        uint64_t pendingReleaseBytes = 0;
        uint32_t pendingUnknown = 0;
        uint64_t backgroundBytes = 0;
        uint32_t backgroundBatches = 0, backgroundResources = 0, releaseFallbacks = 0;

        bool ReleaseBusy() const
        {
            return releaseJob && releaseJob->valid() &&
                releaseJob->wait_for(std::chrono::seconds(0)) != std::future_status::ready;
        }

        void RetireResource(ComPtr<ID3D12Resource> res, uint64_t bytes,
            MeshBuffer kind = MeshBuffer::None, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON)
        {
            if (!res) return;
            // This submission follows the last direct frame (including its async
            // join), or waits for it on the compute queue. Its own fence survives
            // replacement of the host's shared fences during reconfiguration.
            retired.push_back({ std::move(res), fenceValue + 1, bytes, kind, state });
            if (bytes == UINT64_MAX) ++pendingUnknown;
            else pendingReleaseBytes += bytes;
        }

        uint32_t ReclaimRetired(uint64_t headroom)
        {
            // BeginPacket checked the fence, including device removal. Only
            // detach the completed prefix, never a later build's resources.
            const auto batch = RetiredBatch::Completed(retired,lastObservedCompletion);
            if (meshPool.bytes && (pressure || (headroom && headroom < (256ull << 20)))) meshPool.Clear();
            if (!batch.count) return 0;
            const auto end = retired.begin() + batch.count;
            // All three resources of a dynamic mesh retire on the same fence.
            // Charge the full batch against pending bytes, but only schedule
            // the resources still owned by the release queue.
            auto releases = batch;
            if (!pressure && headroom >= (256ull << 20))
            {
                for (auto it = retired.begin(); it != end; ++it)
                {
                    if (it->kind == MeshBuffer::None) continue;
                    const auto size = it->resource->GetDesc().Width;
                    if (meshPool.Keep(it->kind,size,*it))
                    {
                        --releases.count;
                        releases.bytes -= size;
                    }
                }
            }
            if (releaseJob && headroom && releases.CanDefer(headroom,ReleaseBusy()))
            {
                try
                {
                    std::vector<RetiredResource> ready(std::make_move_iterator(retired.begin()),
                        std::make_move_iterator(end));
                    // Clear on the worker even if the future retains its callable.
                    // Never capture scene storage, the host or a borrowed pointer.
                    *releaseJob = std::async(std::launch::async, [ready = std::move(ready)]() mutable
                    {
                        ready.clear();
                    });
                    backgroundBytes = releases.bytes;
                    ++backgroundBatches;
                    backgroundResources += releases.count;
                }
                catch (const std::exception&)
                {
                    // A failed launch destroys the capture here. If allocation
                    // failed before the move, erase releases the original prefix.
                    ++releaseFallbacks;
                }
            }
            pendingReleaseBytes -= batch.bytes;
            pendingUnknown -= batch.unknown;
            retired.erase(retired.begin(),end);
            return batch.count;
        }
        ComPtr<ID3D12Resource> top, topScratch, instances, metaUpload;
        static constexpr UINT SubsetCapacity = 2048;
        static constexpr UINT64 InstanceBytes = (Protocol::MaxInstances + 2 * SubsetCapacity) *
            sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        ComPtr<ID3D12Resource> subsets[2], subsetScratch;
        UINT subsetCounts[2]{};
        bool subsetsDisabled = false;

        static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) == 64);
        static constexpr UINT64 IndexOffset = Protocol::MaxInstances * 64;
        static_assert(IndexOffset < (1ull<<32) && IndexOffset % 65536 == 0 && Protocol::MaxInstances < 65536);
        static_assert((Protocol::MaxInstances + 2 * SubsetCapacity) * 4 <= InstanceBytes - IndexOffset);
        ComPtr<ID3D12Resource> compactInstances, shadowTop;
        ComPtr<ID3D12PipelineState> gatherPipeline;
        bool gatherFailed = false, shadowFailed = false, gpuLists = false;
        uint32_t shadowCount = 0, subsetMode = 0, worldCount = 0;
        static constexpr UINT FullWorld = 0x80000000u;
        static constexpr UINT StableTop = 0x40000000u;
        uint32_t fullRefits = 0, sizeRebuilds = 0, churnRebuilds = 0;
        uint32_t layoutSwitches = 0, compactResizes = 0, compactRefits = 0, compactCountRefits = 0;
        uint32_t gapPackets = 0, gapChurn = 0, slotFills = 0, pinnedSlots = 0, missingSlots = 0, capacityRefits = 0;
        uint64_t subsetRevision = 0, uploadedSubsetRevision = 0;
        unsigned reusedIndices = 0, reusedStructures = 0;
        unsigned skippedWorld = 0, skippedGathers = 0, shadowUpdates = 0, shadowRefits = 0;

        bool PrepareGather()
        {
            if (gatherFailed) return false;
            if (compactInstances) return true;
            try
            {
                EnsureGeometryPipelines();
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = skinRoot.Get();
                pso.CS = { DxrGatherInstancesShader, sizeof(DxrGatherInstancesShader) };
                Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&gatherPipeline)), "instance gather");
                compactInstances = Buffer(InstanceBytes + IndexOffset, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true, L"DxrGatheredInstances");
                return true;
            }
            catch (const std::exception&) { gatherFailed = true; return false; }
        }

        // DXR needs exact NumDescs on the CPU. Maintain just three totals
        // per GPU group while the main list is being updated.
        struct SubsetBlock
        {
            int panes = 0, emitters = 0, shadows = 0, world = 0;
            void Adjust(UINT mask, int delta)
            {
                if (mask & 4u) emitters += delta;
                else if (mask & PaneMask) panes += delta;
                if (mask & 1u) shadows += delta;
                // Main queries include solids, thin panes, decal layers and planar insets.
                if (mask & TopPlan::WorldMask) world += delta;
            }
        };
        std::array<SubsetBlock,(Protocol::MaxInstances+63)/64> subsetBlocks{};

        // Reuse the rotating upload tail for block offsets. Only build a
        // shadow hierarchy when removing non-casters saves at least 1/8.
        void GatherSubsets(D3D12_RAYTRACING_INSTANCE_DESC* mapped, UINT count)
        {
            const bool wasCompact = worldCount != 0;
            subsetCounts[0] = subsetCounts[1] = shadowCount = worldCount = 0;
            gpuLists = false;
            if (count < 512) return;
            const bool gatherGlassAndEmitters = !subsetsDisabled && subsetScratch;
            const bool shadow = !(subsetMode & Protocol::PerfDisable::ShadowTop) && !shadowFailed;
            if (!gatherGlassAndEmitters && !shadow) return;
            static_assert(SubsetCapacity <= 65535);
            auto* offsets = reinterpret_cast<uint32_t*>(mapped + Protocol::MaxInstances);
            for (UINT i = 0; i < count; i += 64)
            {
                *offsets++ = subsetCounts[0];
                *offsets++ = subsetCounts[1];
                *offsets++ = shadowCount;
                *offsets++ = UINT(InstanceBytes/64) + worldCount;
                const auto& block = subsetBlocks[i/64];
                worldCount += block.world;
                if (gatherGlassAndEmitters)
                {
                    subsetCounts[0] += block.panes;
                    subsetCounts[1] += block.emitters;
                }
                if (shadow) shadowCount += block.shadows;
            }
            // Remove special-only draws only when all of their queries
            // have dedicated acceleration structures. Preserve InstanceID.
            if (!gatherGlassAndEmitters || (subsetMode & FullWorld) ||
                subsetCounts[0] > SubsetCapacity || subsetCounts[1] > SubsetCapacity ||
                !TopPlan::CompactWorld(count,worldCount,(subsetMode & StableTop) != 0,wasCompact))
                worldCount = 0;
            for (auto& n : subsetCounts) if (n > SubsetCapacity) n = 0;
            if (shadowCount*8u > count*7u) shadowCount = 0;
            const bool gpu = !(subsetMode & Protocol::PerfDisable::GpuGather);
            gpuLists = gpu && (shadowCount || subsetCounts[0]+subsetCounts[1] >= 256) && PrepareGather();
            if (!gpuLists) shadowCount = worldCount = 0;
            if (shadowCount && !shadowTop)
            {
                try { shadowTop = Buffer(top->GetDesc().Width,false,D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE); }
                catch (const std::exception&) { shadowFailed = true; shadowCount = 0; }
            }
            if (!shadowCount && !subsetCounts[0] && !subsetCounts[1]) return;
            if (gpuLists) return;
            UINT cursor[3]{0,subsetCounts[0],subsetCounts[0]+subsetCounts[1]};
            for (UINT i = 0; i < count; ++i)
            {
                const auto& d = previousDescs[i];
                if (!(d.InstanceMask & (PaneMask | 4u))) continue;
                UINT group = (d.InstanceMask & 4u) ? 1u : 0u;
                if (!subsetCounts[group]) continue;
                UINT slot = cursor[group]++;
                mapped[Protocol::MaxInstances + slot] = d;
            }
        }

        void CompactInstances(UINT count, UINT lists, UINT capacity)
        {
            // Pad from a world row, so its BLAS lifetime follows the main
            // gather even when a special-only subset changes independently.
            const UINT padding = (lists & TopPlan::World) ? capacity - worldCount : 0u;
            UINT source = 0;
            if (padding)
            {
                while (source < count && !(previousDescs[source].InstanceMask & TopPlan::WorldMask)) ++source;
                if (source == count || padding >= 2048u || capacity > Protocol::MaxInstances)
                    throw std::runtime_error("invalid compact TLAS padding");
            }
            Transition(compactInstances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->SetComputeRootSignature(skinRoot.Get());
            list->SetComputeRootShaderResourceView(0,instances->GetGPUVirtualAddress());
            list->SetComputeRootShaderResourceView(1,metaBuffer->GetGPUVirtualAddress());
            list->SetComputeRootUnorderedAccessView(2,compactInstances->GetGPUVirtualAddress());
            const UINT args[]{count | (source << 16u),subsetCounts[0] | (subsetCounts[1]<<16u),
                shadowCount | (worldCount << 16u),UINT(IndexOffset) | (padding << 5u) | lists | (worldCount ? 16u : 0u)};
            list->SetComputeRoot32BitConstants(3,4,args,0);
            list->SetPipelineState(gatherPipeline.Get());
            list->Dispatch((count+63)/64,1,1);
            Transition(compactInstances.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        void BuildSubsets(UINT lists, bool refitShadow)
        {
            if (!subsetCounts[0] && !subsetCounts[1] && !shadowCount) return;
            auto address = gpuLists ? compactInstances->GetGPUVirtualAddress() :
                instances->GetGPUVirtualAddress()+IndexOffset;
            for (UINT i = 0; i < 3; ++i)
            {
                const bool shadow = i == 2;
                const UINT n = shadow ? shadowCount : subsetCounts[i];
                if (!n) continue;
                const auto source = address;
                address += n * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
                if (!(lists & (1u << i)))
                {
                    ++reusedStructures;
                    continue;
                }
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
                build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
                build.Inputs.Flags = shadow ?
                    (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) :
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
                build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                build.Inputs.NumDescs = n;
                build.Inputs.InstanceDescs = source;
                build.DestAccelerationStructureData = (shadow ? shadowTop.Get() : subsets[i].Get())->GetGPUVirtualAddress();
                if (shadow)
                {
                    Barrier(topScratch.Get());
                    if (refitShadow && shadowRefits < 64)
                    {
                        build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
                        build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
                        ++shadowRefits;
                        ++shadowUpdates;
                    }
                    else shadowRefits = 0;
                }
                else
                {
                    Barrier(subsetScratch.Get());
                }
                build.ScratchAccelerationStructureData = (shadow ? topScratch.Get() : subsetScratch.Get())->GetGPUVirtualAddress();
                list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
                Barrier(shadow ? shadowTop.Get() : subsets[i].Get());
            }
        }
        ComPtr<ID3D12Resource> normalBuffer, metaBuffer, billboardBuffer, texturePool;
        // Offline size queries only. Never copy or replace a live BLAS.
        static constexpr uint32_t MaxCompactsPerFrame = 64;
        bool measureCompact = false;
        ComPtr<ID3D12Resource> compactInfoGpu, compactInfoReadback;
        uint32_t frameCompactCount = 0;
        uint64_t queriedBytes = 0;
        unsigned freshBottoms = 0, poseRefits = 0, poseReuse = 0;

        void EnsureCompactBuffers()
        {
            if (compactInfoGpu) return;
            compactInfoGpu = Buffer(MaxCompactsPerFrame * sizeof(uint64_t), false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_HEAP_PROPERTIES rh{ D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = MaxCompactsPerFrame * sizeof(uint64_t);
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            device->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&compactInfoReadback));
        }

        struct TextureImage
        {
            ComPtr<ID3D12Resource> resource;
            D3D12_RESOURCE_DESC desc{};
            DXGI_FORMAT format{};
            TextureMeta header{};
            TextureAge age;
            uint64_t allocation = 0;
            uint32_t slots = 0;
            bool ready = false;
        };
        TextureContents<TextureImage> contents;
        uint64_t sharedTextureBytes = 0;
        std::shared_ptr<TextureImage> bindlessTextures[Protocol::MaxBindlessTextures];
        DXGI_FORMAT bindlessFormats[Protocol::MaxBindlessTextures]{};
        TextureDescriptorVersions bindlessVersions;

        // Keep committed resources on RDNA3 to avoid placed-heap aliasing.
        // Replaced textures retire against the next scene submission fence.
        bool CreateBindlessTexture(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& out,
            D3D12_HEAP_FLAGS flags = D3D12_HEAP_FLAG_NONE)
        {
            D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
            const bool ok = SUCCEEDED(device->CreateCommittedResource(&defaultHeap, flags, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out)));
            if (ok && out) out->SetName(L"DxrBindlessTex");
            return ok;
        }

        // Upload on the scene queue. Cross-queue texture copies caused
        // hangs on RDNA3. BeginPacket waits for the slot before reuse.
        SceneUploadCursor uploadCursor;
        uint32_t ringGeometryUploads = 0, stagedGeometryUploads = 0;
        ComPtr<ID3D12Resource> sceneUploadRing;
        uint8_t* sceneUploadRingMapped = nullptr;
        bool uploadRingAttempted = false;

        void EnsureSceneUploadRing()
        {
            if (uploadRingAttempted) return;
            uploadRingAttempted = true;
            try
            {
                auto ring = Buffer(SceneUploadCursor::SlotBytes * SceneUploadCursor::Slots, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrSceneRingUpload");
                D3D12_RANGE noRead{ 0, 0 };
                void* p = nullptr;
                if (SUCCEEDED(ring->Map(0, &noRead, &p)) && p)
                {
                    sceneUploadRing = std::move(ring);
                    sceneUploadRingMapped = static_cast<uint8_t*>(p);
                }
            }
            catch (...) {}
        }

        struct UploadSlice
        {
            ID3D12Resource* buffer = nullptr;
            uint8_t* data = nullptr;
            uint64_t offset = 0;
            bool temporary = false;

            void Finish() const { if (temporary) buffer->Unmap(0,nullptr); }
            D3D12_GPU_VIRTUAL_ADDRESS Address() const { return buffer->GetGPUVirtualAddress()+offset; }
        };

        template<uint64_t Alignment>
        UploadSlice AllocateUpload(uint64_t bytes, const wchar_t* name, bool detailPage = false)
        {
            // Detail builds run on a different fence. Their resources must
            // stay with the detail batch even if the scene ring has room.
            if (!detailPage && sceneUploadRingMapped)
                if (auto offset = uploadCursor.Reserve<Alignment>(packetIndex,bytes))
                    return {sceneUploadRing.Get(),sceneUploadRingMapped+*offset,*offset,false};

            auto owner = Buffer(bytes,true,D3D12_RESOURCE_STATE_GENERIC_READ,true,name);
            const D3D12_RANGE noRead{0,0};
            void* ptr = nullptr;
            if (FAILED(owner->Map(0,&noRead,&ptr)) || !ptr) return {};
            auto* buffer = owner.Get();
            (detailPage ? detail.batch.retained : staging).push_back(std::move(owner));
            return {buffer,static_cast<uint8_t*>(ptr),0,true};
        }

        ComPtr<ID3D12Resource> bottomScratch, dynamicUpload, dynamicScratch, normalPatchUpload;
        uint64_t normalCapacityBytes = 0;
        uint64_t dynamicUploadCapacity = 0;
        uint64_t dynamicScratchCapacity = 0;
        uint64_t normalPatchCapacity = 0;
        uint32_t buildTick = 0, refits = 0;
        // Only CPU-written resources and the allocator rotate. GPU-only buffers stay ordered
        // on the same direct queue as the reflection pass.
        struct Packet
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12Resource> instances, metaUpload, dynamicUpload, normalPatchUpload;
            std::vector<ComPtr<ID3D12Resource>> staging;
            uint64_t dynamicCapacity{}, normalCapacity{}, done{}, revision{}, subsetRevision{};
            UINT index{};
            bool tailsOnly{};

            // Only after the scene fence has drained. Fixed-size resources
            // belong to the device. All content and fence stamps belong to
            // the old scene, including the compact descriptor layout.
            void ResetForScene()
            {
                Packet fresh{};
                fresh.index = index;
                fresh.allocator.Swap(allocator);
                fresh.instances.Swap(instances);
                fresh.metaUpload.Swap(metaUpload);
                *this = std::move(fresh);
            }
        } spare[SceneUploadCursor::Slots-1];
        static_assert(SceneUploadCursor::Slots == 3); // active plus two alternating spares
        UINT packetIndex = 0, nextPacket = 0;
        uint64_t packetDone = 0, revision = 0, currentRevision = 0, fullRevision = 0;
        static constexpr uint32_t DescsPerBlock = 64;
        std::array<uint64_t, (Protocol::MaxInstances + DescsPerBlock - 1) / DescsPerBlock> blockRevision{};

        decltype(blockRevision) tailRevision{};
        bool tailsOnly = false;

        // Each rotating upload buffer can be several scene builds behind.
        // Merge adjacent changed blocks without reading write-combined memory.
        void UploadDescriptors(D3D12_RAYTRACING_INSTANCE_DESC* dst, uint32_t count,
            uint32_t dynamicCount, bool motion, bool blocks)
        {
            const bool packed = gpuLists && worldCount;
            if (packed != tailsOnly) currentRevision = 0;
            tailsOnly = packed;
            const auto& revisions = packed ? tailRevision : blockRevision;
            auto copy = [&](uint32_t first, uint32_t end)
            {
                // Compact TLAS builds source transforms from resident GPU
                // metadata. Only the ID, mask, flags and BLAS address travel.
                if (packed)
                {
                    auto* bytes = reinterpret_cast<uint8_t*>(dst);
                    for (uint32_t i = first; i < end; ++i)
                        std::memcpy(bytes+i*16,reinterpret_cast<const uint8_t*>(&previousDescs[i])+48,16);
                    instanceBytes += uint64_t(end-first)*16;
                    return;
                }
                const size_t bytes = (end - first) * sizeof(*dst);
                std::memcpy(dst + first, previousDescs.data() + first, bytes);
                instanceBytes += bytes;
            };
            if (!blocks || !currentRevision)
                copy(0, motion && currentRevision && currentRevision >= fullRevision ? dynamicCount : count);
            else
            {
                const uint32_t limit = (count + DescsPerBlock - 1) / DescsPerBlock;
                for (uint32_t i = 0; i < limit;)
                {
                    if (revisions[i] <= currentRevision)
                    {
                        ++i;
                        continue;
                    }
                    const auto first = i++;
                    while (i < limit && revisions[i] > currentRevision) ++i;
                    copy(first * DescsPerBlock, (std::min)(count, i * DescsPerBlock));
                }
            }
            currentRevision = revision;
        }

        uint64_t metaBytes = 0, metaCopies = 0, metaChanged = 0, instanceBytes = 0;
        uint32_t prefixPackets = 0;
        uint32_t previousDynamicCount = 0;
        uint32_t previousStaticPins = 0;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> previousDescs;
        std::vector<uint64_t> previousMeshes;
        struct StaticChunk
        {
            ComPtr<ID3D12Resource> blas;
            uint64_t bytes = 0;
            uint32_t lastUsedTick = 0;
            uint32_t count = 0;
            std::vector<uint64_t> meshes;
        };
        std::unordered_map<uint64_t, StaticChunk> staticChunks;
        ComPtr<ID3D12Resource> chunkScratch;
        uint64_t chunkScratchCapacity = 0;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> chunkedDescs;
        std::vector<uint8_t> staticChunkable;
        uint32_t lastPlacedDynamic = 0;
        uint32_t chunkedDynamicCount = 0;
        uint32_t lastChunkedCount = 0;
        bool chunkedValid = false;

        void ClearStaticChunks()
        {
            for (auto& [k, c] : staticChunks)
                if (c.blas) RetireResource(std::move(c.blas), c.bytes, MeshBuffer::None,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
            staticChunks.clear();
            chunkedDescs.clear();
            chunkedValid = false;
            lastChunkedCount = 0;
        }

        bool EvictStaticChunks(const std::vector<uint64_t>& sortedEvictedMeshes)
        {
            if (sortedEvictedMeshes.empty() || staticChunks.empty()) return false;
            bool removed = false;
            for (auto it = staticChunks.begin(); it != staticChunks.end();)
            {
                bool hit = false;
                for (uint64_t id : it->second.meshes)
                {
                    if (std::binary_search(sortedEvictedMeshes.begin(), sortedEvictedMeshes.end(), id))
                    {
                        hit = true;
                        break;
                    }
                }
                if (hit)
                {
                    if (it->second.blas)
                        RetireResource(std::move(it->second.blas), it->second.bytes, MeshBuffer::None,
                            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
                    it = staticChunks.erase(it);
                    removed = true;
                }
                else ++it;
            }
            if (removed) chunkedValid = false;
            return removed;
        }
        struct BuildTrace
        {
            uint32_t frame{},epoch{},serial{};
            LogFunction write{};
            // Retain the last submission per upload slot even without profiling.
            // A GPU error can surface several packets after the offending build.
            uint64_t signal{};
            uint32_t added{}, poses{}, placed{}, main{}, panes{}, emitters{}, shadows{}, gather{};
            const char* mainAction{};
        } buildTrace[SceneUploadCursor::Slots]{};
        static constexpr UINT TimestampsPerPacket = 3;
        LogFunction traceWriter{};
        ComPtr<ID3D12QueryHeap> buildQueries;
        ComPtr<ID3D12Resource> buildResults;
        uint64_t gpuHz = 0, blasTicks = 0, tlasTicks = 0, waitTicks = 0;
        uint64_t sharedPaletteBytes = 0;
        unsigned reusedPoses = 0, updatedPoses = 0, unweightedChanges = 0, mergedPoses = 0, skippedPoseMaps = 0;
        unsigned gpuSamples = 0, skipped = 0, rebuilt = 0, updated = 0;
        float drift = 0;

        bool singlePacket = false;

        void BeginPacket()
        {
            const bool rotate = (shared->Frame.Flags & Protocol::ReflectionFlags::AsyncBuild) != 0;
            if (rotate && !singlePacket)
            {
                auto& p = spare[nextPacket];
                if (!p.allocator)
                {
                    try
                    {
                        p.index = nextPacket + 1;
                        Check(device->CreateCommandAllocator(listType, IID_PPV_ARGS(&p.allocator)), "scene packet allocator");
                        p.instances = Buffer(InstanceBytes, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrInstancesUpload");
                        p.metaUpload = Buffer(Protocol::MaxInstances * sizeof(InstanceMeta), true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrMetaUpload");
                    }
                    catch (const std::exception&)
                    {
                        p = {};
                        singlePacket = true;
                    }
                }
            }
            if (rotate && !singlePacket)
            {
                auto& p = spare[nextPacket];
                nextPacket ^= 1;
                using std::swap;
                swap(packetIndex, p.index);
                swap(allocator, p.allocator);
                swap(instances, p.instances);
                swap(metaUpload, p.metaUpload);
                swap(dynamicUpload, p.dynamicUpload);
                swap(normalPatchUpload, p.normalPatchUpload);
                swap(dynamicUploadCapacity, p.dynamicCapacity);
                swap(normalPatchCapacity, p.normalCapacity);
                swap(staging, p.staging);
                swap(packetDone, p.done);
                swap(currentRevision, p.revision);
                swap(tailsOnly, p.tailsOnly);
                swap(uploadedSubsetRevision, p.subsetRevision);
            }
            else if (spare[0].allocator || spare[1].allocator)
            {
                WaitForSceneFence(fenceValue);
                for (auto& p : spare) p = {};
                nextPacket = 0;
                // The active readback still belongs to the old slot until consumed below.
            }
            WaitForSceneFence(packetDone);
            if (buildResults && packetDone)
            {
                const size_t base = packetIndex * TimestampsPerPacket;
                D3D12_RANGE read{ base * sizeof(uint64_t), (base + TimestampsPerPacket) * sizeof(uint64_t) };
                void* ptr{};
                if (SUCCEEDED(buildResults->Map(0, &read, &ptr)))
                {
                    const auto* t = static_cast<const uint64_t*>(ptr) + base;
                    if (t[2] >= t[1] && t[1] >= t[0])
                    {
                        blasTicks += t[1] - t[0];
                        tlasTicks += t[2] - t[1];
                        ++gpuSamples;
                        const auto& trace=buildTrace[packetIndex];
                        if (trace.write)
                        {
                            uint64_t gpu=0,qpc=0;
                            LARGE_INTEGER a{},b{};
                            QueryPerformanceCounter(&a);
                            if (FAILED(queue->GetClockCalibration(&gpu,&qpc))) qpc=0;
                            QueryPerformanceCounter(&b);
                            trace.write("DX12 build_gpu_frame=%u epoch=%u serial=%u start_tick=%llu blas_tick=%llu end_tick=%llu gpu_hz=%llu gpu_ref=%llu qpc_ref=%llu calibration_ticks=%lld",
                                trace.frame,trace.epoch,trace.serial,t[0],t[1],t[2],gpuHz,gpu,qpc,b.QuadPart-a.QuadPart);
                        }
                    }
                    const D3D12_RANGE none{};
                    buildResults->Unmap(0, &none);
                }
            }
            if (!spare[0].allocator && !spare[1].allocator) packetIndex = 0;
            packetDone = 0;
            uploadCursor = {};
            scatterCursor = 0;
            patches.clear();
            staging.clear();
        }
        bool pressure = false;
        using TransformKey = std::pair<uint64_t, uint32_t>;
        std::vector<Protocol::Instance> lastTransforms;
        // Keep static optical placements across pose-only updates.
        std::array<std::vector<Reflector>,2> reflectors;
        std::array<bool,2> media{};
        std::array<bool,2> lodTransitions{};
        InstanceIndex transformIndex, meshIndex, orderIndex;
        // Publication order follows distance and budget. Keep a separate
        // physical order for TLAS descriptors and the metadata they index.
        struct SlotKey
        {
            uint64_t id;
            uint32_t owner, location;
            bool operator==(const SlotKey&) const = default;
            size_t Hash() const { return InstanceIndex::Hash(id,owner,location); }
        };
        std::vector<SlotKey> slotKeys;
        std::vector<std::array<float, 3>> slotPositions;
        std::vector<uint32_t> slotOrder, pendingSlots;
        std::vector<std::pair<float, uint32_t>> spatialCandidates;
        std::vector<uint8_t> assigned;
        std::vector<Protocol::Instance> staticPacket;
        uint64_t matchedSlots = 0, examinedSlots = 0;
        uint32_t staticReuses = 0, shiftedTails = 0, staticStorefronts = 0, staticEmissives = 0;

        static std::array<float, 3> SlotPosition(const Protocol::Instance& item)
        {
            return { item.Transform[0][3], item.Transform[1][3], item.Transform[2][3] };
        }

        void OrderRange(uint32_t begin, uint32_t end, uint32_t oldBegin, uint32_t oldEnd, bool fixed)
        {
            if (begin == end) return;
            auto key = [&](uint32_t i)
            {
                const auto& item = sceneInput[i];
                return SlotKey{item.Id,item.Owner,fixed ? SlotLocation(item) : 0u};
            };
            // Only unmatched entries need hashing. A full packet can change
            // an arbitrary material without moving the underlying object.
            pendingSlots.clear();
            std::fill(assigned.begin()+begin, assigned.begin()+end, uint8_t{0});
            for (auto slot = begin; slot < end; ++slot)
            {
                const auto input = RebaseInput(slotOrder[slot],oldBegin,oldEnd,begin,end);
                if (slot >= oldBegin && slot < oldEnd && input != UINT32_MAX && slotKeys[slot] == key(input))
                {
                    slotOrder[slot] = input;
                    slotPositions[slot] = SlotPosition(sceneInput[input]);
                    assigned[input] = 1;
                }
                else
                    pendingSlots.push_back(slot);
            }
            examinedSlots += end-begin;
            matchedSlots += end-begin-pendingSlots.size();
            if (pendingSlots.empty()) return;
            orderIndex.Reset(pendingSlots.size());
            for (size_t j = pendingSlots.size(); j-- > 0;)
            {
                const auto slot = pendingSlots[j];
                if (slot >= oldBegin && slot < oldEnd) orderIndex.Insert(slotKeys[slot].Hash(),j);
                slotOrder[slot] = UINT32_MAX;
            }
            for (auto i = begin; i < end; ++i)
            {
                if (assigned[i]) continue;
                const auto identity = key(i);
                auto j = orderIndex.Find(identity.Hash(),true,[&](size_t k)
                    { return slotKeys[pendingSlots[k]] == identity; });
                if (j == InstanceIndex::Missing) continue;
                const auto slot = pendingSlots[j];
                slotOrder[slot] = i;
                slotPositions[slot] = SlotPosition(sceneInput[i]);
                assigned[i] = 1;
                ++matchedSlots;
            }
            // For dynamic instances that did not match by identity (spawns, despawns,
            // or ownerless duplicates), place each replacement into the spatially
            // nearest vacated slot along the dominant spread axis so in-place TLAS
            // refits keep leaf AABBs tight and reduce drift.
            if (!fixed && oldEnd > oldBegin)
            {
                spatialCandidates.clear();
                float lo[3]{ 1e30f, 1e30f, 1e30f }, hi[3]{ -1e30f, -1e30f, -1e30f };
                for (auto i = begin; i < end; ++i)
                {
                    if (assigned[i]) continue;
                    const auto p = SlotPosition(sceneInput[i]);
                    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) continue;
                    for (int a = 0; a < 3; ++a)
                    {
                        if (p[a] < lo[a]) lo[a] = p[a];
                        if (p[a] > hi[a]) hi[a] = p[a];
                    }
                    spatialCandidates.push_back({ 0.f, i });
                }
                if (spatialCandidates.size() > 1)
                {
                    int axis = 0;
                    if (hi[1] - lo[1] > hi[axis] - lo[axis]) axis = 1;
                    if (hi[2] - lo[2] > hi[axis] - lo[axis]) axis = 2;
                    for (auto& c : spatialCandidates)
                        c.first = sceneInput[c.second].Transform[axis][3];
                    std::sort(spatialCandidates.begin(), spatialCandidates.end(),
                        [](const auto& a, const auto& b) { return a.first < b.first; });

                    constexpr float MaxMatchDistSq = 64.f * 64.f;
                    constexpr size_t Window = 32;
                    for (auto slot : pendingSlots)
                    {
                        if (slotOrder[slot] != UINT32_MAX || slot < oldBegin || slot >= oldEnd) continue;
                        const auto oldPos = slotPositions[slot];
                        if (!std::isfinite(oldPos[0]) || !std::isfinite(oldPos[1]) || !std::isfinite(oldPos[2])) continue;
                        const float target = oldPos[axis];
                        const auto it = std::lower_bound(spatialCandidates.begin(), spatialCandidates.end(), target,
                            [](const auto& c, float v) { return c.first < v; });
                        const size_t mid = size_t(it - spatialCandidates.begin());
                        const size_t start = mid > Window ? mid - Window : 0;
                        const size_t stop = (std::min)(spatialCandidates.size(), mid + Window);
                        uint32_t bestInput = UINT32_MAX;
                        float bestDistSq = MaxMatchDistSq;
                        for (size_t k = start; k < stop; ++k)
                        {
                            const uint32_t cand = spatialCandidates[k].second;
                            if (assigned[cand]) continue;
                            const float da = spatialCandidates[k].first - target;
                            if (da * da >= bestDistSq) continue;
                            const auto p = SlotPosition(sceneInput[cand]);
                            const float dx = p[0] - oldPos[0], dy = p[1] - oldPos[1], dz = p[2] - oldPos[2];
                            const float d2 = dx * dx + dy * dy + dz * dz;
                            if (d2 < bestDistSq)
                            {
                                bestDistSq = d2;
                                bestInput = cand;
                            }
                        }
                        if (bestInput != UINT32_MAX)
                        {
                            slotOrder[slot] = bestInput;
                            slotKeys[slot] = key(bestInput);
                            slotPositions[slot] = SlotPosition(sceneInput[bestInput]);
                            assigned[bestInput] = 1;
                        }
                    }
                }
            }
            auto free = begin;
            for (auto slot : pendingSlots)
            {
                if (slotOrder[slot] != UINT32_MAX) continue;
                while (free < end && assigned[free]) ++free;
                if (free == end) throw std::runtime_error("invalid DXR instance permutation");
                slotOrder[slot] = free;
                slotKeys[slot] = key(free);
                slotPositions[slot] = SlotPosition(sceneInput[free]);
                ++free;
            }
        }
        // Mirrors the single GPU metadata table, independent of upload packet rotation.
        std::vector<InstanceMeta> residentMeta;
        SceneMotionFrames motionFrames;

        static void Check(HRESULT hr, const char* message)
        {
            if (FAILED(hr))
                throw std::runtime_error(message);
        }

        ComPtr<ID3D12Resource> Buffer(UINT64 bytes, bool upload, D3D12_RESOURCE_STATES state, bool allowUav = true,
            const wchar_t* debugName = nullptr, const Protocol::Geometry* owner = nullptr)
        {
            const D3D12_HEAP_PROPERTIES heap{ upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT,
                D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = (std::max)(bytes, UINT64(256));
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = (!upload && allowUav) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
            ComPtr<ID3D12Resource> result;
            const auto* name = debugName ? debugName : (upload ? L"DxrSceneUpload" : L"DxrSceneBuf");
            const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&result));
            if (FAILED(hr))
            {
                char error[256]{};
                std::snprintf(error, sizeof(error), "could not create scene buffer %ls (%llu bytes, heap %u, state 0x%X): 0x%08X",
                    name, desc.Width, unsigned(heap.Type), unsigned(state), unsigned(hr));
                throw std::runtime_error(error);
            }
            NameBuffer(result.Get(),name,owner,bytes);
            return result;
        }

        void NameBuffer(ID3D12Resource* result, const wchar_t* name, const Protocol::Geometry* owner, UINT64 bytes)
        {
            // DRED can report a recently freed allocation at the fault VA.
            // Include the logical range and build identity so adjacent pages
            // and repeated uses of the same mesh ID can be distinguished.
            wchar_t label[160];
            if (owner && std::swprintf(label, std::size(label), L"%ls mesh %016llX frame %u VA %016llX bytes %llu",
                name, static_cast<unsigned long long>(owner->Id), shared->Frame.FrameIndex,
                static_cast<unsigned long long>(result->GetGPUVirtualAddress()), static_cast<unsigned long long>(bytes)) > 0)
                name = label;
            result->SetName(name);
        }

        ComPtr<ID3D12Resource> DynamicBuffer(MeshBuffer kind, uint64_t size, D3D12_RESOURCE_STATES state,
            const wchar_t* name, const Protocol::Geometry& mesh, bool& reused)
        {
            auto slot = meshPool.Take(kind,size);
            reused = slot.resource != nullptr;
            if (!reused)
            {
                ++meshPoolMisses;
                return Buffer(size,false,state,kind != MeshBuffer::Bind,name,&mesh);
            }
            ++meshPoolHits;
            NameBuffer(slot.resource.Get(),name,&mesh,size);
            if (slot.state != state) Transition(slot.resource.Get(),slot.state,state);
            return std::move(slot.resource);
        }

        bool Init(ID3D12Device* adapter, ID3D12CommandQueue* direct)
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            if (FAILED(adapter->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
                options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 || FAILED(adapter->QueryInterface(IID_PPV_ARGS(&device))))
                return false;
            queue = direct;
            listType = (queue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
                ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
            D3D12_QUERY_HEAP_DESC q{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, SceneUploadCursor::Slots * TimestampsPerPacket, 0 };
            if (SUCCEEDED(queue->GetTimestampFrequency(&gpuHz)) && gpuHz &&
                SUCCEEDED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&buildQueries))))
            {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                d.Width = q.Count * sizeof(uint64_t);
                d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
                d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buildResults)))) buildQueries.Reset();
            }
            Check(device->CreateCommandAllocator(listType, IID_PPV_ARGS(&allocator)), "could not create scene allocator");
            Check(device->CreateCommandList(0, listType, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "could not create scene list");
            if (list) list->SetName(L"DxrSceneBuildList");
            Check(list->Close(), "could not close scene list");
            Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "could not create scene fence");
            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event)
                throw std::runtime_error("could not create scene fence event");

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
            inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            inputs.NumDescs = static_cast<UINT>(Protocol::MaxInstances);
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &sizes);
            if (!sizes.ResultDataMaxSizeInBytes || !sizes.ScratchDataSizeInBytes)
                throw std::runtime_error("could not size the top-level acceleration structure");
            top = Buffer(sizes.ResultDataMaxSizeInBytes, false, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, L"DxrWorldTlas");
            topScratch = Buffer((std::max)(sizes.ScratchDataSizeInBytes, sizes.UpdateScratchDataSizeInBytes), false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            inputs.NumDescs = SubsetCapacity;
            device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &sizes);
            if (sizes.ResultDataMaxSizeInBytes && sizes.ScratchDataSizeInBytes)
            {
                try
                {
                    for (UINT i = 0; i < 2; ++i)
                        subsets[i] = Buffer(sizes.ResultDataMaxSizeInBytes, false, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                            true, i ? L"DxrEmitterTlas" : L"DxrPaneTlas");
                    subsetScratch = Buffer(sizes.ScratchDataSizeInBytes, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                catch (const std::exception&)
                {
                    for (auto& r : subsets) r.Reset();
                    subsetScratch.Reset();
                }
            }
            instances = Buffer(InstanceBytes, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrInstancesUpload");
            metaUpload = Buffer(Protocol::MaxInstances * sizeof(InstanceMeta), true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrMetaUpload");
            metaBuffer = Buffer(Protocol::MaxInstances * sizeof(InstanceMeta), false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            billboardBuffer = Buffer(Protocol::MaxBillboards * sizeof(Protocol::Billboard), false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
            blasBudgetMiB = std::clamp(shared->Frame.BlasBudgetMiB, Protocol::MinBlasBudgetMiB, Protocol::MaxBlasBudgetMiB);
            // Material SRVs use the slot index directly. The table stores
            // only the LOD scale and opacity bits.
#ifdef FF_DXR_OMM
            hardwareOpacity=SupportsOpacityMaps(device.Get());
#endif
            atlasTexture.Reset();
            atlasBytes = 0;
            texturePool = Buffer(TextureTableBytes, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            return true;
        }

        void Barrier(ID3D12Resource* resource)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = resource;
            list->ResourceBarrier(1, &barrier);
        }

        void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resource;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            list->ResourceBarrier(1, &barrier);
        }

        // Source mip chains are tightly packed in D3D12 subresource order.
        // Row padding and placement alignment belong only to the upload heap.
        struct TextureFootprints
        {
            static constexpr UINT Capacity = SurfaceAtlas::Levels * SurfaceAtlas::Count;
            static_assert(Capacity >= Protocol::MaxTextureMips);
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[Capacity];
            UINT rows[Capacity];
            UINT64 pitches[Capacity], bytes = 0;
            UINT count;

            TextureFootprints(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT subresources)
                : count(subresources)
            {
                if (!count || count > Capacity) throw std::runtime_error("invalid DXR texture layout");
                device->GetCopyableFootprints(&desc,0,count,0,layouts,rows,pitches,&bytes);
            }

            bool Fits(uint64_t sourceBytes) const
            {
                if (!bytes || bytes == UINT64_MAX) return false;
                for (UINT m = 0; m < count; ++m)
                {
                    const uint64_t size = pitches[m]*rows[m];
                    if (size > sourceBytes) return false;
                    sourceBytes -= size;
                }
                return sourceBytes == 0;
            }

            void Write(uint8_t* mapped, const uint8_t* src) const
            {
                for (UINT m = 0; m < count; ++m)
                {
                    auto* row = mapped + layouts[m].Offset;
                    if (pitches[m] == layouts[m].Footprint.RowPitch)
                    {
                        const size_t size = size_t(pitches[m])*rows[m];
                        std::memcpy(row,src,size);
                        src += size;
                        continue;
                    }
                    for (UINT r = 0; r < rows[m]; ++r)
                    {
                        std::memcpy(row + size_t(r)*layouts[m].Footprint.RowPitch,src,size_t(pitches[m]));
                        src += pitches[m];
                    }
                }
            }

            void Copy(ID3D12GraphicsCommandList* cmd, ID3D12Resource* tex, ID3D12Resource* upload, UINT64 offset) const
            {
                for (UINT m = 0; m < count; ++m)
                {
                    D3D12_TEXTURE_COPY_LOCATION to{ tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                    to.SubresourceIndex = m;
                    D3D12_TEXTURE_COPY_LOCATION from{ upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                    from.PlacedFootprint = layouts[m];
                    from.PlacedFootprint.Offset += offset;
                    cmd->CopyTextureRegion(&to,0,0,0,&from,nullptr);
                }
            }
        };

        bool UploadAtlas()
        {
            if (atlasTexture) return false;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = desc.Height = SurfaceAtlas::Side;
            desc.DepthOrArraySize = SurfaceAtlas::Count;
            desc.MipLevels = SurfaceAtlas::Levels;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            ComPtr<ID3D12Resource> atlas;
            Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,IID_PPV_ARGS(&atlas)),"could not create DXR surface atlas");
            atlas->SetName(L"DxrSurfaceAtlas");
            const TextureFootprints layout(device.Get(),desc,SurfaceAtlas::Count*SurfaceAtlas::Levels);
            if (!layout.Fits(SurfaceAtlas::Bytes)) throw std::runtime_error("invalid DXR atlas layout");
            const auto& pixels = SurfaceAtlas::Pixels();
            auto upload = Buffer(layout.bytes,true,D3D12_RESOURCE_STATE_GENERIC_READ,true,L"DxrAtlasUpload");
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0,0};
            Check(upload->Map(0,&noRead,&mapped),"could not map surface atlas");
            layout.Write(static_cast<uint8_t*>(mapped),reinterpret_cast<const uint8_t*>(pixels.data()));
            upload->Unmap(0,nullptr);
            layout.Copy(list.Get(),atlas.Get(),upload.Get(),0);
            Transition(atlas.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            staging.push_back(std::move(upload));
            atlasBytes = device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
            if (!atlasBytes || atlasBytes == UINT64_MAX) atlasBytes = SurfaceAtlas::Bytes;
            atlasTexture = std::move(atlas);
            return true;
        }

        // Each descriptor page lives until BeginPacket waits on the matching
        // allocator fence. A dispatch exposes only the preceding mip as an SRV.
        static constexpr UINT MipPageSize = 4096;
        std::vector<ComPtr<ID3D12DescriptorHeap>> mipPages[SceneUploadCursor::Slots];
        ComPtr<ID3D12RootSignature> mipRoot;
        ComPtr<ID3D12PipelineState> mipPipeline;
        bool mipFailed = false;
        bool PrepareMips(UINT cursor, UINT levels)
        {
            if (levels < 2 || mipFailed) return false;
            if (!mipPipeline)
            {
                D3D12_DESCRIPTOR_RANGE ranges[2]{};
                ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                ranges[0].NumDescriptors = ranges[1].NumDescriptors = 1;
                ranges[1].OffsetInDescriptorsFromTableStart = 1;
                D3D12_ROOT_PARAMETER params[2]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[0].DescriptorTable = {2,ranges};
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[1].Constants.Num32BitValues = 1;
                D3D12_ROOT_SIGNATURE_DESC layout{};
                layout.NumParameters = 2;
                layout.pParameters = params;
                const auto sampler = LinearClampSampler();
                layout.NumStaticSamplers = 1;
                layout.pStaticSamplers = &sampler;
                ComPtr<ID3DBlob> blob;
                mipFailed = true;
                if (FAILED(D3D12SerializeRootSignature(&layout,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr)) ||
                    FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&mipRoot))))
                    return false;
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = mipRoot.Get();
                pso.CS = {DxrReduceTextureShader,sizeof(DxrReduceTextureShader)};
                if (FAILED(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&mipPipeline)))) return false;
                mipFailed = false;
            }
            auto& pages = mipPages[packetIndex];
            while (pages.size()*MipPageSize < cursor+2*(levels-1))
            {
                D3D12_DESCRIPTOR_HEAP_DESC desc{};
                desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                desc.NumDescriptors = MipPageSize;
                desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                ComPtr<ID3D12DescriptorHeap> heap;
                if (FAILED(device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) return false;
                pages.push_back(std::move(heap));
            }
            return true;
        }

        void GenerateMips(ID3D12Resource* tex, const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT viewFormat, UINT& cursor)
        {
            const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            // UploadTextures only records copies and these dispatches between textures.
            if (!cursor)
            {
                list->SetComputeRootSignature(mipRoot.Get());
                list->SetPipelineState(mipPipeline.Get());
            }
            list->SetComputeRoot32BitConstant(1,viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,0);
            for (UINT level=1;level<desc.MipLevels;++level,cursor+=2)
            {
                auto* heap = mipPages[packetIndex][cursor/MipPageSize].Get();
                if (cursor%MipPageSize == 0) list->SetDescriptorHeaps(1,&heap);
                auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
                auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
                cpu.ptr += (cursor%MipPageSize)*stride;
                gpu.ptr += (cursor%MipPageSize)*stride;
                D3D12_SHADER_RESOURCE_VIEW_DESC src{};
                src.Format = viewFormat;
                src.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                src.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                src.Texture2D.MostDetailedMip = level-1;
                src.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(tex,&src,cpu);
                cpu.ptr += stride;
                D3D12_UNORDERED_ACCESS_VIEW_DESC dst{};
                dst.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                dst.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                dst.Texture2D.MipSlice = level;
                device->CreateUnorderedAccessView(tex,nullptr,&dst,cpu);
                // Only level zero was uploaded. Make the preceding result readable
                // together with the next write, leaving untouched mips in COPY_DEST.
                D3D12_RESOURCE_BARRIER pair[2]{};
                pair[0].Type = pair[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                pair[0].Transition = {tex,level-1,level == 1 ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                pair[1].Transition = {tex,level,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                list->ResourceBarrier(2,pair);
                list->SetComputeRootDescriptorTable(0,gpu);
                list->Dispatch((std::max(1u,UINT(desc.Width)>>level)+7)/8,(std::max(1u,desc.Height>>level)+7)/8,1);
            }
            D3D12_RESOURCE_BARRIER last{};
            last.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            last.Transition = {tex,UINT(desc.MipLevels)-1,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            list->ResourceBarrier(1,&last);
        }

        // One CPU job per submission. It reads only the validated packet,
        // creates committed resources and computes immutable metadata. No
        // command list, descriptor, or slot changes hands with the worker.
        struct TextureStats
        {
            uint64_t prepare = 0, create = 0, join = 0, copy = 0, late = 0;
            uint32_t created = 0, hits = 0, paged = 0, fallback = 0;
            bool background = false;
        };
        struct TextureBatch
        {
            std::vector<std::shared_ptr<TextureImage>> images;
            TextureStats stats;
            uint64_t waitValue = 0;
        };
        // One paging operation can be outstanding. Keep its references even
        // if recording fails before Execute or the host replaces its fences.
        struct TexturePaging
        {
            ComPtr<ID3D12Fence> fence;
            uint64_t value = 0;
            bool disabled = false;
            std::vector<ComPtr<ID3D12Resource>> pending;

            void Retire()
            {
                if (!pending.empty() && fence->GetCompletedValue() >= value) pending.clear();
            }

            bool Available(ID3D12Device* device)
            {
                if (disabled || !pending.empty()) return false;
                if (!fence && FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))))
                {
                    disabled = true;
                    return false;
                }
                return true;
            }
        } paging;

        bool CreateTextureImage(TextureImage& image, bool page, TextureStats& stats)
        {
            LARGE_INTEGER start{}, end{};
            QueryPerformanceCounter(&start);
            if (page && !paging.disabled)
            {
                if (CreateBindlessTexture(image.desc,image.resource,D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT))
                    paging.pending.push_back(image.resource);
                else
                {
                    paging.disabled = true;
                    ++stats.fallback;
                }
            }
            if (!image.resource) CreateBindlessTexture(image.desc,image.resource);
            QueryPerformanceCounter(&end);
            stats.create += end.QuadPart-start.QuadPart;
            stats.created += bool(image.resource);
            return image.resource != nullptr;
        }

        bool SingleLevel(TextureImage& image, TextureStats& stats)
        {
            image.resource.Reset();
            image.desc.MipLevels = 1;
            image.desc.Format = image.format;
            image.desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            return CreateTextureImage(image,false,stats);
        }

        void PrepareTextures(TextureBatch& batch, bool cache, bool mips)
        {
            LARGE_INTEGER start{}, end{};
            QueryPerformanceCounter(&start);
            auto& stats = batch.stats;
            const bool page = stats.background && paging.Available(device.Get());
            batch.images.reserve(textureUploads.size());
            std::vector<TextureImage*> requests;
            for (const auto& entry : textureUploads)
            {
                const auto& record = entry.record;
                const auto* pixels = shared->TextureData + entry.offset;
                const auto create = [&]() -> std::shared_ptr<TextureImage>
                {
                    auto image = std::make_shared<TextureImage>();
                    auto& desc = image->desc;
                    const uint32_t bc = record.Flags & Protocol::TextureFlags::FormatMask;
                    const UINT copies = Protocol::TextureUploadLevels(record);
                    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    desc.Width = record.Width;
                    desc.Height = record.Height;
                    desc.DepthOrArraySize = 1;
                    desc.MipLevels = UINT16(copies);
                    const bool srgb = (record.Flags & Protocol::TextureFlags::Srgb) != 0;
                    image->format = bc == Protocol::TextureFlags::Bc1 ?
                        (srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM) :
                        bc == Protocol::TextureFlags::Bc2 ?
                        (srgb ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM) :
                        bc == Protocol::TextureFlags::Bc3 ?
                        (srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM) :
                        (srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
                    desc.Format = image->format;
                    desc.SampleDesc.Count = 1;
                    const UINT levels = std::bit_width(std::max(record.Width,record.Height));
                    if (!bc && mips && levels > 1)
                    {
                        desc.MipLevels = UINT16(levels);
                        if (srgb) desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
                        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    }
                    const auto before = paging.pending.size();
                    if (!CreateTextureImage(*image,page,stats) &&
                        (desc.MipLevels <= copies || !SingleLevel(*image,stats))) return {};
                    if (paging.pending.size() > before) requests.push_back(image.get());
                    image->allocation = device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
                    image->header.scale = std::sqrt(float(record.Width * record.Height));
                    BuildTextureOpacity(image->header.opacity,record,pixels,desc.MipLevels);
                    return image;
                };
                batch.images.push_back(cache ? contents.Resolve(record,pixels,entry.bytes,create) : create());
            }
            if (!requests.empty())
            {
                std::vector<ID3D12Pageable*> resources;
                for (auto* image : requests) resources.push_back(image->resource.Get());
                const auto hr = device->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET,
                    UINT(resources.size()),resources.data(),paging.fence.Get(),paging.value+1);
                if (SUCCEEDED(hr))
                {
                    batch.waitValue = ++paging.value;
                    stats.paged = uint32_t(requests.size());
                }
                else
                {
                    // Unsupported runtimes and budget denials must leave
                    // no unresident image reachable by a shader or copy.
                    paging.pending.clear();
                    paging.disabled = true;
                    for (auto* image : requests) image->resource.Reset();
                    for (auto* image : requests)
                    {
                        CreateTextureImage(*image,false,stats);
                        ++stats.fallback;
                    }
                }
            }
            QueryPerformanceCounter(&end);
            stats.prepare = end.QuadPart-start.QuadPart;
        }

        struct Patch
        {
            ID3D12Resource* source;
            uint64_t from, to, bytes;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
        };
        std::vector<Patch> patches;
        static constexpr UINT ScatterSlots = 1024;
        ComPtr<ID3D12RootSignature> scatterRoot;
        ComPtr<ID3D12PipelineState> scatterPipeline;
        ComPtr<ID3D12DescriptorHeap> scatterHeaps[SceneUploadCursor::Slots];
        bool scatterFailed = false;
        UINT scatterCursor = 0, scatterBatches = 0, scatterCopies = 0, directCopies = 0;

        bool PrepareScatter()
        {
            if (scatterFailed) return false;
            scatterFailed = true;
            if (!scatterPipeline)
            {
                D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,UINT_MAX,1,0,0};
                D3D12_ROOT_PARAMETER params[3]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[1].DescriptorTable = {1,&range};
                params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                D3D12_ROOT_SIGNATURE_DESC layout{};
                layout.NumParameters = 3;
                layout.pParameters = params;
                ComPtr<ID3DBlob> blob;
                if (FAILED(D3D12SerializeRootSignature(&layout,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr)) ||
                    FAILED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&scatterRoot))))
                    return false;
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = scatterRoot.Get();
                pso.CS = {DxrScatterShader,sizeof(DxrScatterShader)};
                if (FAILED(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&scatterPipeline)))) return false;
            }
            auto& heap = scatterHeaps[packetIndex];
            if (!heap)
            {
                D3D12_DESCRIPTOR_HEAP_DESC desc{};
                desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                desc.NumDescriptors = ScatterSlots;
                desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                if (FAILED(device->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) return false;
            }
            scatterFailed = false;
            return true;
        }

        bool ScatterPatches(ID3D12Resource* target)
        {
            if (patches.size() < ScatterJob::Minimum || !sceneUploadRingMapped || scatterFailed ||
                (shared->Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::PoseCopies)) return false;
            UINT groups = 0, views = 0;
            ID3D12Resource* last = nullptr;
            for (const auto& patch : patches)
            {
                const auto n = ScatterJob::Groups(patch.from,patch.to,patch.bytes);
                if (!n || n > ScatterJob::MaxGroups-groups ||
                    !(patch.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) return false;
                groups += n;
                if (patch.source != last)
                {
                    if (++views > ScatterSlots-scatterCursor || patch.source->GetDesc().Width > UINT32_MAX) return false;
                    last = patch.source;
                }
            }
            if (!PrepareScatter()) return false;
            // Descriptor ranges and jobs share the packet allocator's fence.
            auto offset = uploadCursor.Reserve<16>(packetIndex,uint64_t(groups)*sizeof(ScatterJob));
            if (!offset) return false;
            auto* dst = sceneUploadRingMapped + *offset;
            auto* heap = scatterHeaps[packetIndex].Get();
            const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
            auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
            cpu.ptr += scatterCursor*stride;
            gpu.ptr += scatterCursor*stride;
            last = nullptr;
            UINT index = 0;
            for (const auto& patch : patches)
            {
                if (last != patch.source)
                {
                    last = patch.source;
                    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    view.Buffer.NumElements = UINT(last->GetDesc().Width/4);
                    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    device->CreateShaderResourceView(last,&view,cpu);
                    cpu.ptr += stride;
                    ++index;
                }
                for (uint64_t at=0; at<patch.bytes; at+=ScatterJob::Chunk)
                {
                    const ScatterJob job{index-1,UINT(patch.from+at),UINT(patch.to+at),
                        UINT((std::min)(patch.bytes-at,uint64_t(ScatterJob::Chunk)))};
                    std::memcpy(dst,&job,sizeof(job));
                    dst += sizeof(job);
                }
            }
            scatterCursor += views;
            Transition(target,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->SetDescriptorHeaps(1,&heap);
            list->SetComputeRootSignature(scatterRoot.Get());
            list->SetPipelineState(scatterPipeline.Get());
            list->SetComputeRootShaderResourceView(0,sceneUploadRing->GetGPUVirtualAddress()+*offset);
            list->SetComputeRootDescriptorTable(1,gpu);
            list->SetComputeRootUnorderedAccessView(2,target->GetGPUVirtualAddress());
            list->Dispatch(groups,1,1);
            Transition(target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ++scatterBatches;
            scatterCopies += UINT(patches.size());
            return true;
        }

        // Callers supply disjoint destination ranges and retain each source
        // until the packet completes. Small or unsupported batches stay copies.
        void FlushPatches(ID3D12Resource* target)
        {
            if (patches.empty()) return;
            if (!ScatterPatches(target))
            {
                Transition(target,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
                for (const auto& p : patches)
                {
                    const bool ready = (p.state & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
                    if (!ready) Transition(p.source,p.state,D3D12_RESOURCE_STATE_COPY_SOURCE);
                    list->CopyBufferRegion(target,p.to,p.source,p.from,p.bytes);
                    if (!ready) Transition(p.source,D3D12_RESOURCE_STATE_COPY_SOURCE,p.state);
                }
                Transition(target,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                directCopies += UINT(patches.size());
            }
            patches.clear();
        }

        void UploadTextures(TextureBatch& batch)
        {
            if (textureUploads.empty()) return;
            if (batch.waitValue && paging.fence->GetCompletedValue() < batch.waitValue)
                Check(queue->Wait(paging.fence.Get(),batch.waitValue),"could not order texture residency");
            EnsureSceneUploadRing();
            UINT mipCursor = 0;
            const auto headers = AllocateUpload<16>(TextureTableBytes,L"DxrTextureMetadata");
            if (!headers.data) throw std::runtime_error("could not map texture metadata upload");

            TextureUpdates updates;
            size_t next = 0;
            for (const auto& entry : textureUploads)
            {
                const auto& record = entry.record;
                const auto* pixels = shared->TextureData + entry.offset;
                const uint32_t index = record.Slot - 1;
                const UINT copies = Protocol::TextureUploadLevels(record);
                auto& image = batch.images[next++];
                if (image && image->ready) ++batch.stats.hits;
                else if (image && image->resource)
                {
                    auto& desc = image->desc;
                    if (desc.MipLevels > copies && !PrepareMips(mipCursor,desc.MipLevels))
                    {
                        if (SingleLevel(*image,batch.stats))
                        {
                            image->allocation = device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
                            BuildTextureOpacity(image->header.opacity,record,pixels,1);
                        }
                    }
                    const TextureFootprints layout(device.Get(),desc,copies);
                    const auto upload = image->resource && layout.Fits(entry.bytes) ?
                        AllocateUpload<D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT>(layout.bytes,L"DxrTexFallbackUpload") : UploadSlice{};
                    if (upload.data)
                    {
                        layout.Write(upload.data,pixels);
                        upload.Finish();
                        auto* tex = image->resource.Get();
                        layout.Copy(list.Get(),tex,upload.buffer,upload.offset);
                        if (desc.MipLevels > copies) GenerateMips(tex,desc,image->format,mipCursor);
                        else Transition(tex,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        image->ready = true;
                    }
                }
                if (!image || !image->ready)
                {
                    image.reset();
                    ++failedTextureUploads;
                }
                auto& old = bindlessTextures[index];
                if (old && old == image) continue;
                staticTexturesChanged |= staticTextures[index];
                const auto oldBytes = textures.slots[index].allocation;
                if (old)
                {
                    if (--old->slots) sharedTextureBytes -= oldBytes;
                    else RetireResource(old->resource,oldBytes ? oldBytes : UINT64_MAX);
                }
                old = image;
                bindlessFormats[index] = image ? image->format : DXGI_FORMAT_UNKNOWN;
                bindlessVersions.Mark(index);
                uint32_t bytes = 0;
                if (image)
                {
                    bytes = entry.bytes;
                    for (UINT m = copies; m < image->desc.MipLevels; ++m)
                        bytes += 4u*std::max(1u,record.Width>>m)*std::max(1u,record.Height>>m);
                }
                textures.Set(index,bytes,image ? image->allocation : 0);
                if (image)
                {
                    if (image->slots) sharedTextureBytes += textures.slots[index].allocation;
                    ++image->slots;
                    image->age.seen = buildTick;
                }
                const TextureMeta header = image ? image->header : TextureMeta{};
                std::memcpy(coverage[index].words,header.opacity,sizeof(header.opacity));
                ++coverage[index].version;
                const uint64_t at = uint64_t(index) * sizeof(header);
                std::memcpy(headers.data + at,&header,sizeof(header));
                updates.Mark(index);
            }
            headers.Finish();
            updates.ForEachSpan([&](uint32_t first, uint32_t count)
            {
                const uint64_t at = uint64_t(first) * sizeof(TextureMeta);
                patches.push_back({headers.buffer,headers.offset+at,at,uint64_t(count)*sizeof(TextureMeta)});
            });
            FlushPatches(texturePool.Get());
        }

        // Priority hints never evict a texture. Skip demotion on partial
        // packets, whose unchanged static suffix may still use the image.
        bool prioritySupported = true;
        uint32_t priorityCursor = 0, lowered = 0, restored = 0;
        std::vector<ID3D12Pageable*> priorityObjects;
        std::vector<D3D12_RESIDENCY_PRIORITY> priorityValues;

        void TouchTexture(uint32_t slot)
        {
            if (!slot || slot > Protocol::MaxTextureSlots || !prioritySupported) return;
            const auto& image = bindlessTextures[slot-1];
            if (image && image->age.Touch(buildTick))
            {
                priorityObjects.push_back(image->resource.Get());
                priorityValues.push_back(D3D12_RESIDENCY_PRIORITY_NORMAL);
                ++restored;
            }
        }

        void UpdateTexturePriorities(bool full)
        {
            if (!prioritySupported) return;
            for (const auto& w : shared->Frame.Windows)
                TouchTexture(w.TextureSlot);
            for (uint32_t i = 0; i < (std::min)(shared->BillboardCount,Protocol::MaxBillboards); ++i)
                TouchTexture(shared->Billboards[i].TextureSlot);
            if (full)
            {
                for (uint32_t n = 0; n < 128; ++n)
                {
                    const auto& image = bindlessTextures[priorityCursor];
                    priorityCursor = (priorityCursor+1) % Protocol::MaxTextureSlots;
                    if (!image || !image->age.Cool(buildTick)) continue;
                    priorityObjects.push_back(image->resource.Get());
                    priorityValues.push_back(D3D12_RESIDENCY_PRIORITY_LOW);
                    ++lowered;
                }
            }
            if (priorityObjects.empty()) return;
            if (FAILED(device->SetResidencyPriority(UINT(priorityObjects.size()),priorityObjects.data(),priorityValues.data())))
                prioritySupported = false;
            priorityObjects.clear();
            priorityValues.clear();
        }

        ComPtr<ID3D12RootSignature> skinRoot;
        ComPtr<ID3D12PipelineState> skinVertices, skinFaces;

        void EnsureGeometryPipelines()
        {
            if (!skinFaces)
            {
                D3D12_ROOT_PARAMETER params[4]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                params[1].Descriptor.ShaderRegister = 1;
                params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[3].Constants.Num32BitValues = 4;
                D3D12_ROOT_SIGNATURE_DESC desc{};
                desc.NumParameters = 4;
                desc.pParameters = params;
                ComPtr<ID3DBlob> blob;
                Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "skin root layout");
                Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                    IID_PPV_ARGS(skinRoot.ReleaseAndGetAddressOf())), "skin root");
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = skinRoot.Get();
                pso.CS = { DxrSkinShader, sizeof(DxrSkinShader) };
                Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(skinVertices.ReleaseAndGetAddressOf())), "skin vertices");
                pso.CS = { DxrFacesShader, sizeof(DxrFacesShader) };
                Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(skinFaces.ReleaseAndGetAddressOf())), "skin faces");
            }
        }

        struct SkinDispatch
        {
            SkinAddresses skin;
            ID3D12Resource* output;
            D3D12_GPU_VIRTUAL_ADDRESS palette;
            uint32_t vertices, indices, bones, flags;
            D3D12_RESOURCE_STATES before;
        };
        std::vector<SkinDispatch> skinDispatches;
        std::vector<D3D12_RESOURCE_BARRIER> skinBarriers;

        // PosePlan emits one job per unique destination. Group independent
        // vertex dispatches and face dispatches around a single UAV barrier
        // batch. Refit only after every output is readable by the BLAS builder.
        D3D12_RESOURCE_STATES SkinBatch(const SkinDispatch* jobs, size_t count)
        {
            EnsureGeometryPipelines();
            auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!(shared->Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::PoseCopies))
                state |= D3D12_RESOURCE_STATE_COPY_SOURCE;
            const auto barriers = [&](unsigned phase)
            {
                skinBarriers.clear();
                for (size_t i = 0; i < count; ++i)
                {
                    const auto& job = jobs[i];
                    if (!phase && job.before == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) continue;
                    D3D12_RESOURCE_BARRIER barrier{};
                    if (phase == 1)
                    {
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        barrier.UAV.pResource = job.output;
                    }
                    else
                    {
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barrier.Transition.pResource = job.output;
                        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        barrier.Transition.StateBefore = phase ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : job.before;
                        barrier.Transition.StateAfter = phase ? state : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    }
                    skinBarriers.push_back(barrier);
                }
                if (!skinBarriers.empty()) list->ResourceBarrier(UINT(skinBarriers.size()),skinBarriers.data());
            };
            list->SetComputeRootSignature(skinRoot.Get());
            for (unsigned phase = 0; phase < 2; ++phase)
            {
                barriers(phase);
                list->SetPipelineState(phase ? skinFaces.Get() : skinVertices.Get());
                for (size_t i = 0; i < count; ++i)
                {
                    const auto& job = jobs[i];
                    // Faces consumes the posed output and bind data. With one
                    // job all arguments survive the pipeline change and barrier.
                    if (!phase || count > 1)
                    {
                        list->SetComputeRootShaderResourceView(0, job.skin.bind);
                        if (!phase && (!i || job.palette != jobs[i-1].palette))
                            list->SetComputeRootShaderResourceView(1, job.palette);
                        list->SetComputeRootUnorderedAccessView(2, job.skin.posed);
                        const uint32_t counts[]{job.vertices,job.indices,job.bones,job.flags};
                        list->SetComputeRoot32BitConstants(3, 4, counts, 0);
                    }
                    list->Dispatch(((phase ? job.indices / 3 : job.vertices) + 63) / 64, 1, 1);
                }
            }
            barriers(2);
            return state;
        }

#ifdef FF_DXR_OMM
        // Uniform OMM indices need no persistent OMM array. Bound the entire UV
        // triangle, including every touched cell, and leave all mixed triangles
        // to the shader. Unknown-opaque preserves the full alpha test.
        D3D12_GPU_VIRTUAL_ADDRESS UniformOpacity(const Protocol::Geometry& mesh,const uint8_t* data,uint32_t slot,bool detailPage)
        {
            const auto* indices=reinterpret_cast<const uint32_t*>(data+mesh.Vertices*12);
            const auto* uv=indices+mesh.Indices;
            const bool unitUV=(mesh.Flags & Protocol::GeometryFlags::UnitUV)!=0;
            const auto& map=coverage[slot-1];
            const unsigned count=mesh.Indices/3;
            std::vector<uint32_t> values(count,uint32_t(D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_OPAQUE));
            unsigned known=0;
            for (unsigned i=0;i<count;++i)
            {
                int lo[2]={INT_MAX,INT_MAX},hi[2]={INT_MIN,INT_MIN};
                bool valid=true;
                for (unsigned j=0;j<3;++j)
                {
                    const auto ix=indices[i*3+j];
                    if (ix>=mesh.Vertices) return {};
                    if (!unitUV && !Protocol::FiniteHalf2(uv[ix]))
                    {
                        valid = false;
                        break;
                    }
                    for (int axis=0;axis<2;++axis)
                    {
                        const auto bits=uv[ix]>>(axis*16);
                        int v=int(std::floor((unitUV ? Protocol::UnitUVChannel(bits) : Protocol::DecodeHalf(bits))*8.f));
                        lo[axis]=(std::min)(lo[axis],v);
                        hi[axis]=(std::max)(hi[axis],v);
                    }
                }
                if (!valid || hi[0]-lo[0]>=8 || hi[1]-lo[1]>=8) continue;
                unsigned state=3;
                for (int y=lo[1];state && y<=hi[1];++y)
                    for (int x=lo[0];state && x<=hi[0];++x)
                        state &= map.words[(y&7)/2] >> (2*((x&7)+8*(y&1)));
                if (state!=1 && state!=2) continue;
                values[i]=state==1 ? uint32_t(D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_TRANSPARENT) :
                    uint32_t(D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_OPAQUE);
                ++known;
            }
            if (!known) return {};
            const auto upload = AllocateUpload<16>(count*4ull,L"DxrOpacityUpload",detailPage);
            if (!upload.data) return 0; // keep shader coverage
            std::memcpy(upload.data,values.data(),count*4ull);
            upload.Finish();
            return upload.Address();
        }
#endif

        IndexedBlasSizes<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO> blasSizes;
        struct BlasAllocations
        {
            uint64_t ticks = 0, skinTicks = 0;
            uint32_t created = 0, sharedRanges = 0, skinCreated = 0, skinReused = 0;
        };
        struct BlasBatch
        {
            StaticBlasPages pages;
            BlasScratch scratch;
            ComPtr<ID3D12Resource> buffers[Protocol::MaxNewMeshes];
            BlasAllocations allocations;
        };

        bool BuildBottom(const MeshUpload& input, uint32_t& requiredBytes, BlasBatch* batch)
        {
            const bool detailPage = !batch;
            const auto& mesh = input.mesh;
            const auto* data = input.data;
            constexpr UINT PositionSize = 3 * sizeof(float);
            const auto vertexBytes = uint64_t(mesh.Vertices) * PositionSize;
            const auto indexBytes = uint64_t(mesh.Indices) * sizeof(uint32_t);
            const bool hasUvs = (mesh.Flags & Protocol::GeometryFlags::HasUvs) != 0;
            const bool unitUV = (mesh.Flags & Protocol::GeometryFlags::UnitUV) != 0;
            const auto uvChannel = [unitUV](uint32_t bits) {
                return unitUV ? Protocol::UnitUVChannel(bits) : Protocol::DecodeHalf(bits);
            };
            const bool hasColors = (mesh.Flags & Protocol::GeometryFlags::HasColors) != 0;
            const bool cutout = (mesh.Flags & Protocol::GeometryFlags::Cutout) != 0;
            const bool emissive = (mesh.Flags & Protocol::GeometryFlags::Emissive) != 0;
            const bool dynamic = (mesh.Flags & Protocol::GeometryFlags::Dynamic) != 0;
            const bool storefront = (mesh.Flags & Protocol::GeometryFlags::Storefront) != 0;
            D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
            geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags = emissive ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION :
                cutout ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.VertexCount = mesh.Vertices;
            geometry.Triangles.VertexBuffer.StrideInBytes = PositionSize;
            geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geometry.Triangles.IndexCount = mesh.Indices;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = dynamic
                ? (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE)
                : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            build.Inputs.NumDescs = 1;
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = &geometry;
            const bool rigidOpaque = !dynamic && !cutout && !emissive && !storefront;
            const bool emitCompact = measureCompact && rigidOpaque && !detailPage && frameCompactCount < MaxCompactsPerFrame;
            if (emitCompact) build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
            uint32_t opacitySlot=0;
            auto* inputs=&geometry.Triangles;
#ifdef FF_DXR_OMM
            auto triangles=geometry.Triangles;
            D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC linkage{};
            if (hardwareOpacity && cutout && !dynamic && !emissive && !storefront && hasUvs)
                if (const auto it=opacitySlots.find(mesh.Id);it!=opacitySlots.end())
                    if (auto indices=UniformOpacity(mesh,data,it->second,detailPage))
                    {
                        opacitySlot=it->second;
                        inputs=&triangles;
                        linkage.OpacityMicromapIndexFormat=DXGI_FORMAT_R32_UINT;
                        linkage.OpacityMicromapIndexBuffer={indices,4};
                        geometry.Type=D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
                        geometry.OmmTriangles={&triangles,&linkage};
                        build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DISABLE_OMMS;
                    }
#endif
            const auto querySizes = [&]()
            {
                // Prebuild can inspect address presence but cannot read GPU
                // memory. Both streams will be bound before recording the build.
                inputs->VertexBuffer.StartAddress = inputs->IndexBuffer = instances->GetGPUVirtualAddress();
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
                device->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs,&info);
                return info;
            };
            const auto sizes = geometry.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES
                ? blasSizes.Get(mesh.Vertices,mesh.Indices,uint32_t(geometry.Flags),uint32_t(build.Inputs.Flags),querySizes)
                : querySizes();
            requiredBytes = UINT32_MAX;
            if (!sizes.ResultDataMaxSizeInBytes || !sizes.ScratchDataSizeInBytes)
                return false;
            const auto allocationBytes = [](uint64_t size)
            {
                constexpr uint64_t alignMask = Protocol::BlasAlignment - 1;
                return (size + alignMask) & ~alignMask;
            };
            const bool posedNormals = dynamic && (mesh.Flags & Protocol::GeometryFlags::HasNormals);
            const uint64_t vertexNormalBytes = posedNormals ? uint64_t(mesh.Vertices)*4 : 0;
            const bool posedTangents = dynamic && hasUvs && (mesh.Flags & Protocol::GeometryFlags::Tangents);
            const uint32_t poseFlags = (posedNormals ? Bottom::Corners : 0u) | (posedTangents ? Bottom::TangentPairs : 0u) |
                (dynamic ? Bottom::PoseDelta : 0u) | (posedTangents && unitUV ? Bottom::UnitUV : 0u);
            const uint64_t bindAttributes = indexBytes + uint64_t(mesh.Vertices)*20;
            const auto bindBytes = bindAttributes + vertexNormalBytes + (posedTangents ? uint64_t(mesh.Vertices)*4 : 0);
            const auto posedBytes = vertexBytes + Bottom::PoseWords(poseFlags,mesh.Indices,mesh.Vertices)*4ull + vertexNormalBytes;
            const auto rasterBytes = !dynamic && (shared->Frame.SceneEpoch & Protocol::RasterEpoch) ? vertexBytes + indexBytes : 0u;
            const auto bytes = allocationBytes(sizes.ResultDataMaxSizeInBytes) +
                (dynamic ? allocationBytes(posedBytes) + allocationBytes(bindBytes) : rasterBytes);
            const uint32_t worldBudget = (blasBudgetMiB << 20) - Protocol::StorefrontBlasBudgetBytes;
            const uint64_t limit = storefront ? Protocol::StorefrontBlasBudgetBytes : worldBudget;
            const uint64_t taken = storefront ? residentStorefrontBytes : residentBytes - residentStorefrontBytes;
            if (bytes > limit)
                return false;
            // Leave room for streaming base meshes, including a teleport burst.
            requiredBytes = static_cast<uint32_t>(bytes);
            if (detailPage && detail.bytes+bytes>Protocol::Detail::PageBudget(worldBudget,taken-detail.bytes))
                return false;
            if (taken > limit - bytes)
                return false;

            // Compute packed object-space geometric normals and per-triangle half2 UVs
            const auto* verts = reinterpret_cast<const float*>(data);
            const auto* idx = reinterpret_cast<const uint32_t*>(data + vertexBytes);
            const auto* vertUvs = hasUvs ? reinterpret_cast<const uint32_t*>(data + vertexBytes + indexBytes) : nullptr;
            const auto* vertColors = hasColors ? reinterpret_cast<const uint32_t*>(data + vertexBytes + indexBytes +
                (hasUvs ? uint64_t(mesh.Vertices) * sizeof(uint32_t) : 0)) : nullptr;
            const uint32_t triCount = mesh.Indices / 3;
            std::vector<uint32_t> normals(dynamic ? 0u : triCount);
            // Bound sampling metadata independently of the BLAS size. The full
            // mesh remains visible to all rays, including the cosine estimator.
            std::vector<EmitterTriangle> guides;
            float guideAreas2[16]{};
            // Four direct-mapped opaque face candidates per rigid mesh.
            // Keep the original three positions, without normal or UV quantisation.
            float blockers[4][9]{}, areas[4]{};
            bool hasBlockers = false;
            const bool tangents = hasUvs && !dynamic && (mesh.Flags & Protocol::GeometryFlags::Tangents);
            const auto colourWords = Protocol::ColourWordsPerTriangle(mesh.Flags);
            const uint32_t tangentBase = triCount * (3u + colourWords);
            const uint32_t smoothBase = tangentBase + (tangents ? triCount * 2u : 0u);
            const auto* smooth = !dynamic && (mesh.Flags & Protocol::GeometryFlags::HasNormals) ?
                reinterpret_cast<const uint32_t*>(data + vertexBytes + indexBytes +
                    uint64_t(mesh.Vertices)*4*(int(hasUvs)+int(hasColors))) : nullptr;
            // Density is indexed backwards from UV0. Keep all other stream offsets relative to UV0.
            const uint32_t poseIndices = triCount + smoothBase + (smooth ? mesh.Indices : 0u);
            // Appending four optional blocker faces used to relocate all
            // triangle attributes. Reserve their space without uploading
            // unused words or shifting the raster data on meshes with none.
            constexpr size_t blockerWords = sizeof(blockers) / sizeof(uint32_t);
            const size_t rasterWords = rasterBytes / sizeof(uint32_t);
            const size_t attributeWords = size_t(poseIndices) + (dynamic ? mesh.Indices : 0u);
            std::vector<uint32_t> attributes;
            attributes.reserve(attributeWords + rasterWords + (rigidOpaque ? blockerWords : 0u));
            attributes.resize(attributeWords);
            auto* uvs = attributes.data() + triCount;
            for (uint32_t t = 0; t < triCount; ++t)
            {
                const uint32_t i0 = idx[t * 3 + 0];
                const uint32_t i1 = idx[t * 3 + 1];
                const uint32_t i2 = idx[t * 3 + 2];
                if (!Protocol::ValidTriangle(mesh,i0,i1,i2))
                {
                    // The original index buffer goes to both DXR and the
                    // skinning pass. Reject this mesh without a budget retry.
                    requiredBytes = UINT32_MAX;
                    return false;
                }
                if (vertUvs)
                {
                    uvs[t * 3 + 0] = vertUvs[i0];
                    uvs[t * 3 + 1] = vertUvs[i1];
                    uvs[t * 3 + 2] = vertUvs[i2];
                }
                if (smooth)
                {
                    const auto offset = smoothBase + t * 3u;
                    uvs[offset] = smooth[i0];
                    uvs[offset+1] = smooth[i1];
                    uvs[offset+2] = smooth[i2];
                }
                if (colourWords == 1u)
                    uvs[triCount*3u+t] = Protocol::PackAmbientCorner(vertColors[i0]) |
                        (Protocol::PackAmbientCorner(vertColors[i1]) << 10u) |
                        (Protocol::PackAmbientCorner(vertColors[i2]) << 20u);
                else if (vertColors)
                {
                    const auto c = (triCount + t) * 3u;
                    uvs[c] = vertColors[i0];
                    uvs[c + 1] = vertColors[i1];
                    uvs[c + 2] = vertColors[i2];
                }
                if (dynamic)
                {
                    // Relative offsets to per-vertex motion survive repacking.
                    // Write them here while the validated indices are hot.
                    auto* dst = attributes.data() + poseIndices + t*3u;
                    dst[0] = poseIndices + 2u*(mesh.Vertices-i0);
                    dst[1] = poseIndices + 2u*(mesh.Vertices-i1);
                    dst[2] = poseIndices + 2u*(mesh.Vertices-i2);
                    if (!vertUvs) continue;
                }
                const float* p0 = verts + i0 * 3;
                const float* p1 = verts + i1 * 3;
                const float* p2 = verts + i2 * 3;
                const float ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
                const float vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
                const float nx = uy*vz-uz*vy, ny = uz*vx-ux*vz, nz = ux*vy-uy*vx;
                const float area2 = nx*nx + ny*ny + nz*nz;
                if (!dynamic) normals[t] = Protocol::PackOctNormal(nx,ny,nz);
                if (rigidOpaque)
                {
                    const unsigned bin = t & 3u;
                    if (area2 > 0.04f && area2 > areas[bin] && std::isfinite(area2))
                    {
                        areas[bin] = area2;
                        std::memcpy(blockers[bin], p0, 12);
                        std::memcpy(blockers[bin]+3, p1, 12);
                        std::memcpy(blockers[bin]+6, p2, 12);
                        hasBlockers = true;
                    }
                }
                if (emissive && !dynamic && !storefront && hasUvs)
                {
                    const auto smallest = std::min_element(std::begin(guideAreas2),std::end(guideAreas2));
                    if (std::isfinite(area2) && area2 > *smallest)
                    {
                        const EmitterTriangle tri{ {p0[0],p0[1],p0[2]}, {ux,uy,uz}, {vx,vy,vz} };
                        const auto at = size_t(smallest - guideAreas2);
                        if (at == guides.size()) guides.push_back(tri);
                        else guides[at] = tri;
                        *smallest = area2;
                    }
                }
                if (vertUvs)
                {
                    const float u0 = uvChannel(vertUvs[i0]), v0 = uvChannel(vertUvs[i0] >> 16);
                    const float du = uvChannel(vertUvs[i1]) - u0;
                    const float dv = uvChannel(vertUvs[i1] >> 16) - v0;
                    const float eu = uvChannel(vertUvs[i2]) - u0;
                    const float ev = uvChannel(vertUvs[i2] >> 16) - v0;
                    const float det = du*ev - dv*eu;
                    const float area = std::sqrt(area2);
                    if (area > 1e-10f)
                    {
                        const float scale = std::sqrt(std::abs(det)/area);
                        if (std::isfinite(scale)) std::memcpy(&attributes[triCount-1-t], &scale, sizeof(scale));
                    }
                    // Match the degenerate-UV fallback in dxrskin.hlsl.
                    if (!tangents || !std::isfinite(det) || std::abs(det) <= 1e-10f) continue;
                    const float sign = det < 0.f ? -1.0f : 1.0f;
                    uvs[tangentBase + t * 2] = Protocol::PackOctNormal(sign*(ux*ev-vx*dv), sign*(uy*ev-vy*dv), sign*(uz*ev-vz*dv));
                    uvs[tangentBase + t * 2 + 1] = Protocol::PackOctNormal(sign*(vx*du-ux*eu), sign*(vy*du-uy*eu), sign*(vz*du-uz*eu));
                }
            }

            const uint8_t* palette = nullptr;
            const uint8_t* bindWeights = nullptr;
            const UINT64 paletteOffset = (bindBytes + 15) & ~UINT64(15);
            const auto upload = AllocateUpload<16>(dynamic ? paletteOffset + mesh.Reserved * 48 : vertexBytes + indexBytes,
                L"DxrBlasUpload",detailPage);
            if (!upload.data) throw std::runtime_error("could not map geometry upload");
            if (!detailPage)
            {
                if (upload.temporary) ++stagedGeometryUploads;
                else ++ringGeometryUploads;
            }
            auto* dst = upload.data;
            if (dynamic)
            {
                const auto bindNormals = data + vertexBytes + indexBytes + uint64_t(mesh.Vertices)*4*(int(hasUvs)+int(hasColors));
                const auto weights = bindNormals + vertexNormalBytes;
                std::memcpy(dst, idx, indexBytes);
                std::memcpy(dst + indexBytes, data, vertexBytes);
                std::memcpy(dst + indexBytes + vertexBytes, weights, uint64_t(mesh.Vertices)*8);
                if (posedNormals) std::memcpy(dst + bindAttributes, bindNormals, vertexNormalBytes);
                if (posedTangents) std::memcpy(dst + bindAttributes + vertexNormalBytes, vertUvs, uint64_t(mesh.Vertices)*4);
                bindWeights = weights;
                palette = input.palette ? input.palette : weights + uint64_t(mesh.Vertices)*8;
                std::memcpy(dst + paletteOffset, palette, mesh.Reserved * 48);
            }
            else std::memcpy(dst, data, vertexBytes + indexBytes);
            upload.Finish();
            ComPtr<ID3D12Resource> persistentVb, persistentIb, staticGeom;
            auto vertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (!dynamic && rigidOpaque && !detailPage && vertexBytes && indexBytes)
            {
                staticGeom = Buffer(vertexBytes + indexBytes, false, D3D12_RESOURCE_STATE_COPY_DEST, true, L"DxrStaticGeom");
                list->CopyBufferRegion(staticGeom.Get(), 0, upload.buffer, upload.offset, vertexBytes + indexBytes);
                Transition(staticGeom.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (dynamic)
            {
                LARGE_INTEGER start{}, finish{};
                if (batch) QueryPerformanceCounter(&start);
                bool reusedVb = false, reusedIb = false;
                persistentVb = DynamicBuffer(MeshBuffer::Vertices,allocationBytes(posedBytes),
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"DxrDynVb",mesh,reusedVb);
                persistentIb = DynamicBuffer(MeshBuffer::Bind,allocationBytes(bindBytes),
                    D3D12_RESOURCE_STATE_COPY_DEST,L"DxrDynBindIb",mesh,reusedIb);
                if (batch)
                {
                    QueryPerformanceCounter(&finish);
                    const auto hits = uint32_t(reusedVb) + uint32_t(reusedIb);
                    batch->allocations.skinTicks += finish.QuadPart - start.QuadPart;
                    batch->allocations.skinCreated += 2 - hits;
                    batch->allocations.skinReused += hits;
                }
                list->CopyBufferRegion(persistentIb.Get(), 0, upload.buffer, upload.offset, bindBytes);
                Transition(persistentIb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                inputs->VertexBuffer.StartAddress = persistentVb->GetGPUVirtualAddress();
                inputs->IndexBuffer = persistentIb->GetGPUVirtualAddress();
                const SkinDispatch bind{{inputs->IndexBuffer,inputs->VertexBuffer.StartAddress},persistentVb.Get(),upload.Address()+paletteOffset,
                    mesh.Vertices,mesh.Indices,(mesh.Flags & Protocol::GeometryFlags::Deform) ? 0u : mesh.Reserved,poseFlags,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                vertexState = SkinBatch(&bind,1);
            }
            else
            {
                inputs->VertexBuffer.StartAddress = upload.Address();
                inputs->IndexBuffer = inputs->VertexBuffer.StartAddress + vertexBytes;
            }

            const uint64_t scratchCapacity = bottomScratch ? bottomScratch->GetDesc().Width : 0;
            ComPtr<ID3D12Resource> pageScratch;
            if (detailPage)
                pageScratch = Buffer(sizes.ScratchDataSizeInBytes,false,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            else if (sizes.ScratchDataSizeInBytes > scratchCapacity)
            {
                batch->scratch = {};
                if (bottomScratch)
                    staging.push_back(std::move(bottomScratch));
                bottomScratch = Buffer((std::max)(sizes.ScratchDataSizeInBytes, (std::max)(scratchCapacity * 2, uint64_t(8ull << 20))),
                    false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            // Only share immutable BLAS recorded together. Each Bottom keeps
            // its own reference until its retirement fence. Admission still
            // charges a full page per mesh, an upper bound even after eviction.
            static_assert(StaticBlasPages::Alignment == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
            const auto range = batch && !dynamic ? batch->pages.Reserve(sizes.ResultDataMaxSizeInBytes) : std::nullopt;
            ComPtr<ID3D12Resource> result;
            if (range && range->offset)
            {
                result = batch->buffers[range->page];
                ++batch->allocations.sharedRanges;
            }
            else
            {
                LARGE_INTEGER start{}, finish{};
                if (batch) QueryPerformanceCounter(&start);
                bool reused = false;
                result = dynamic ? DynamicBuffer(MeshBuffer::Result,allocationBytes(sizes.ResultDataMaxSizeInBytes),
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,L"DxrBlasDynamic",mesh,reused) :
                    Buffer(range ? StaticBlasPages::Bytes : sizes.ResultDataMaxSizeInBytes,false,
                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,true,L"DxrBlasStatic");
                if (batch && !reused)
                {
                    QueryPerformanceCounter(&finish);
                    batch->allocations.ticks += finish.QuadPart - start.QuadPart;
                    ++batch->allocations.created;
                    if (range) batch->buffers[range->page] = result;
                }
            }
            build.DestAccelerationStructureData = result->GetGPUVirtualAddress() + (range ? range->offset : 0);
            build.ScratchAccelerationStructureData = (detailPage ? pageScratch.Get() : bottomScratch.Get())->GetGPUVirtualAddress();
            if (batch)
            {
                const auto rangeScratch = batch->scratch.Reserve(sizes.ScratchDataSizeInBytes,bottomScratch->GetDesc().Width);
                if (rangeScratch.barrier)
                {
                    Barrier(bottomScratch.Get());
                    ++scratchWraps;
                }
                ++scratchBuilds;
                build.ScratchAccelerationStructureData += rangeScratch.offset;
            }
            if (detailPage)
            {
                detail.batch.list->BuildRaytracingAccelerationStructure(&build,0,nullptr);
                detail.batch.retained.push_back(std::move(pageScratch));
            }
            else if (emitCompact)
            {
                EnsureCompactBuffers();
                if (compactInfoGpu && compactInfoReadback)
                {
                    const uint32_t cSlot = frameCompactCount++;
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postDesc{};
                    postDesc.DestBuffer = compactInfoGpu->GetGPUVirtualAddress() + uint64_t(cSlot) * sizeof(uint64_t);
                    postDesc.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
                    list->BuildRaytracingAccelerationStructure(&build, 1, &postDesc);
                    queriedBytes += sizes.ResultDataMaxSizeInBytes;
                }
                else throw std::runtime_error("cannot allocate BLAS size query buffers");
            }
            else
                list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            // Build() orders the entire batch before TLAS construction.
            Bottom entry{};
            entry.sourceFlags = mesh.Flags;
            entry.result = std::move(result);
            entry.address = build.DestAccelerationStructureData;
            entry.bytes = bytes;
            entry.normals = std::move(normals);
            entry.emitters = std::move(guides);
            if (hasBlockers)
            {
                const auto first = attributes.size();
                entry.blockerOffset = static_cast<uint32_t>(first-triCount);
                attributes.resize(first + blockerWords);
                std::memcpy(attributes.data()+first,blockers,sizeof(blockers));
            }
            if (rasterWords)
            {
                const auto first = attributes.size();
                entry.rasterOffset = uint32_t(triCount + first);
                attributes.resize(first + rasterWords);
                std::memcpy(attributes.data()+first,data,rasterBytes);
            }
            if (dynamic) entry.poseIndices = poseIndices;
            entry.uvs = std::move(attributes);
            entry.colors = hasColors;
            entry.smoothOffset = smooth ? smoothBase : 0u;
            entry.tangents = tangents;
            entry.dynamic = dynamic;
            entry.poseFlags = poseFlags;
            entry.deform = (mesh.Flags & Protocol::GeometryFlags::Deform) != 0;
            if (palette) entry.pose.assign(palette, palette + mesh.Reserved * 48);
            if (palette && !entry.deform)
            {
                // Same four byte weights and indices as dxrskin.hlsl. A
                // clothing mesh often uses only a few bones of a shared rig.
                entry.bindPaletteBytes = mesh.Reserved * 48;
                auto weights = bindWeights;
                for (uint32_t v = 0; v < mesh.Vertices; ++v, weights += 8)
                    for (unsigned j = 0; j < 4; ++j)
                    {
                        const unsigned bone = weights[4+j];
                        if (weights[j] && bone < mesh.Reserved)
                            entry.weightedBones[bone/64] |= uint64_t{1} << (bone%64);
                    }
            }
            entry.cutout = cutout;
            entry.opacitySlot=opacitySlot;
            if (opacitySlot) entry.opacityVersion=coverage[opacitySlot-1].version;
            entry.emissive = emissive;
            entry.storefront = storefront;
            if (mesh.Vertices)
            {
                for (int axis = 0; axis < 3; ++axis)
                {
                    float lo = verts[axis], hi = lo;
                    for (uint32_t j = 1; j < mesh.Vertices; ++j)
                    {
                        lo = std::min(lo, verts[j * 3 + axis]);
                        hi = std::max(hi, verts[j * 3 + axis]);
                    }
                    entry.bounds[0][axis] = lo;
                    entry.bounds[1][axis] = hi;
                }
            }
            entry.vertices = mesh.Vertices;
            entry.indices = mesh.Indices;
            if (dynamic) entry.skin = {inputs->IndexBuffer,inputs->VertexBuffer.StartAddress};
            entry.vertexBuffer = std::move(persistentVb);
            entry.vertexState = vertexState;
            entry.indexBuffer = std::move(persistentIb);
            entry.staticGeom = std::move(staticGeom);
            entry.staticIndexOffset = vertexBytes;
            entry.rigidOpaque = rigidOpaque && !detailPage;
            entry.updateScratchBytes = (std::max)(sizes.UpdateScratchDataSizeInBytes, UINT64(256));
            if (detailPage)
            {
                entry.availableAfter=detail.batch.serial+1;
                entry.requestedAt=buildTick;
                detail.pages.emplace(mesh.Id,std::move(entry));
                detail.bytes+=bytes;
            }
            else bottoms.emplace(mesh.Id, std::move(entry));
            residentBytes += bytes;
            if (storefront)
                residentStorefrontBytes += bytes;
            return true;
        }

        void UpdateBottom(Bottom& bottom, D3D12_GPU_VIRTUAL_ADDRESS scratchStart)
        {
            constexpr UINT PositionSize = 3 * sizeof(float);
            bottom.refitFrame = shared->Frame.FrameIndex;
            D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
            geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags = bottom.emissive ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION :
                bottom.cutout ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.VertexCount = bottom.vertices;
            geometry.Triangles.VertexBuffer.StartAddress = bottom.skin.posed;
            geometry.Triangles.VertexBuffer.StrideInBytes = PositionSize;
            geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geometry.Triangles.IndexCount = bottom.indices;
            geometry.Triangles.IndexBuffer = bottom.skin.bind;

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            build.Inputs.NumDescs = 1;
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = &geometry;
            build.SourceAccelerationStructureData = bottom.address;
            build.DestAccelerationStructureData = bottom.address;
            build.ScratchAccelerationStructureData = scratchStart;
            list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        }

        void WaitForSceneFence(uint64_t value)
        {
            auto completed = fence->GetCompletedValue();
            if (completed == UINT64_MAX)
                throw std::runtime_error("device removed during scene build");
            lastObservedCompletion = completed;
            if (completed < value)
            {
                LARGE_INTEGER start{}, end{};
                QueryPerformanceCounter(&start);
                if (!D3D12Sync::WaitPending(fence.Get(), value, event, 1000, completed))
                    throw std::runtime_error(completed == UINT64_MAX ?
                        "device removed while waiting for scene build" : "scene build wait failed or timed out");
                lastObservedCompletion = completed;
                QueryPerformanceCounter(&end);
                waitTicks += end.QuadPart - start.QuadPart;
            }
        }

        std::map<uint32_t, uint32_t> holes;
        uint64_t attributeUploads = 0, peakBytes = 0, sampleStart = 0;
        uint64_t skippedStaging = 0, skippedTransitions = 0;
        uint32_t evictions = 0, repacks = 0;
        uint32_t attributeGrows = 0;
        uint64_t migratedBytes = 0, maxAttributeTicks = 0, maxResizeTicks = 0;
        // Keep a single coherent breakdown of the slowest build in the
        // reporting window. Unrelated stage peaks can occur on different frames.
        struct BuildStages
        {
            BlasAllocations allocations;
            TextureStats texture;
            LARGE_INTEGER begin, packet, reclaimed, residency, textures, geometry, instances, end;
            uint64_t wait;
            uint32_t frame, textureBytes, meshes, refits, releases;
        } slowest{};
        uint64_t buildTicks = 0, maxBuildTicks = 0;
        uint32_t buildCount = 0, textureBatches = 0, workerBatches = 0;
        TextureStats streaming{};

        void FreeWords(uint32_t offset, uint32_t count)
        {
            auto next = holes.lower_bound(offset);
            if (next != holes.end() && offset + count == next->first)
            {
                count += next->second;
                next = holes.erase(next);
            }
            if (next != holes.begin())
            {
                auto prev = std::prev(next);
                if (prev->first + prev->second == offset)
                {
                    offset = prev->first;
                    count += prev->second;
                    holes.erase(prev);
                }
            }
            if (offset + count == normalWords)
                normalWords = offset;
            else
                holes.emplace(offset, count);
        }

        // Each mesh owns a contiguous range in a single raw buffer. When
        // growing, keep offsets and patch changed rows after the GPU copy.
        void UploadAttributes(std::vector<Bottom*>& added, const std::vector<Bottom*>& updated, uint64_t headroom)
        {
            if (added.empty() && updated.empty())
                return;
            LARGE_INTEGER begin{};
            QueryPerformanceCounter(&begin);
            const auto previousWords = normalWords;
            for (auto* mesh : added)
            {
                const auto n = mesh->Words();
                auto hole = std::find_if(holes.begin(), holes.end(), [n](const auto& h) { return h.second >= n; });
                if (hole != holes.end())
                {
                    mesh->triangleOffset = hole->first;
                    if (hole->second > n)
                        holes.emplace(hole->first + n, hole->second - n);
                    holes.erase(hole);
                }
                else
                {
                    mesh->triangleOffset = normalWords;
                    normalWords += n;
                }
            }
            uint64_t freeWords = 0;
            if (uint64_t(normalWords) * 4 > normalCapacityBytes)
                for (const auto& hole : holes) freeWords += hole.second;
            AttributePlan plan(normalCapacityBytes,previousWords,normalWords,freeWords);
            constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ComPtr<ID3D12Resource> nextBuffer;
            if (plan.PreferMigration(normalWords,headroom))
            {
                // Allocation is the only speculative step. Preserve the old
                // offsets and the original compact plan until it succeeds.
                const AttributePlan migration(normalCapacityBytes,previousWords,normalWords,0);
                try
                {
                    nextBuffer = Buffer(migration.capacity,false,readState,true,L"DxrNormalBuffer");
                    plan = migration;
                }
                catch (const std::runtime_error&)
                {
                    if (FAILED(device->GetDeviceRemovedReason())) throw;
                }
            }
            const bool repack = plan.repack;
            const bool grow = plan.capacity > normalCapacityBytes;
            if (repack)
            {
                holes.clear();
                normalWords = 0;
                added.clear();
                ++repacks;
                for (auto* pool : {&bottoms,&detail.pages})
                    for (auto& [id, mesh] : *pool)
                    {
                        mesh.triangleOffset = normalWords;
                        normalWords += mesh.Words();
                        added.push_back(&mesh);
                    }
                if (uint64_t(normalWords) * 4 > normalCapacityBytes)
                    throw std::runtime_error("inconsistent DXR attribute free ranges");
            }
            else if (grow)
            {
                if (!nextBuffer)
                    nextBuffer = Buffer(plan.capacity,false,readState,true,L"DxrNormalBuffer");
                if (plan.copyBytes)
                {
                    Transition(normalBuffer.Get(),readState,D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Transition(nextBuffer.Get(),readState,D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyBufferRegion(nextBuffer.Get(),0,normalBuffer.Get(),0,plan.copyBytes);
                    // Finish the prefix copy before overlapping patches to
                    // reused holes and this packet's animated normals.
                    Transition(nextBuffer.Get(),D3D12_RESOURCE_STATE_COPY_DEST,readState);
                    migratedBytes += plan.copyBytes;
                    ++attributeGrows;
                }
                RetireResource(std::move(normalBuffer),normalCapacityBytes);
                normalBuffer = std::move(nextBuffer);
                normalCapacityBytes = plan.capacity;
            }

            // GPU-skinned normals never pass through mapped memory. Reserve
            // upload space only for static normals and newly supplied UV data.
            const bool packed = !(shared->Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::PoseCopies);
            uint64_t bytes = 0;
            for (const auto* mesh : added)
            {
                if (!packed || !mesh->dynamic) bytes += mesh->NormalWords() * 4ull;
                bytes += mesh->uvs.size() * 4ull;
            }
            // Only dynamic meshes can receive a pose update.
            if (!packed && !repack)
                for (const auto* mesh : updated) bytes += mesh->NormalWords() * 4ull;
            attributeUploads += bytes;
            void* mapped = nullptr;
            if (bytes)
            {
                if (!normalPatchUpload || bytes > normalPatchCapacity)
                {
                    if (normalPatchUpload)
                        staging.push_back(std::move(normalPatchUpload));
                    normalPatchCapacity = (bytes + 65535) & ~uint64_t(65535);
                    normalPatchUpload = Buffer(normalPatchCapacity, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrNormalPatchUpload");
                }
                const D3D12_RANGE noRead{ 0, 0 };
                Check(normalPatchUpload->Map(0, &noRead, &mapped), "could not map scene attributes");
            }
            uint64_t cursor = 0;
            auto write = [&](const Bottom& mesh, bool full)
            {
                const auto normalBytes = mesh.NormalWords() * 4ull;
                const auto uvBytes = full ? mesh.uvs.size() * 4 : 0;
                const UINT64 offset = mesh.triangleOffset * 4ull;
                if (mesh.dynamic)
                {
                    auto* vb = mesh.vertexBuffer.Get();
                    patches.push_back({vb,UINT64(mesh.vertices)*12,offset,normalBytes,mesh.vertexState});
                    if (mesh.vertexState & D3D12_RESOURCE_STATE_COPY_SOURCE) skippedTransitions += 2;
                    if (!packed) cursor += normalBytes;
                    else
                    {
                        attributeUploads += normalBytes;
                        skippedStaging += normalBytes;
                    }
                }
                const auto cpuNormals = mesh.dynamic ? 0 : normalBytes;
                const auto upload = cpuNormals + uvBytes;
                if (!upload) return;
                auto* dst = static_cast<uint8_t*>(mapped) + cursor;
                if (cpuNormals) std::memcpy(dst, mesh.normals.data(), cpuNormals);
                if (uvBytes) std::memcpy(dst + cpuNormals, mesh.uvs.data(), uvBytes);
                patches.push_back({normalPatchUpload.Get(),cursor,offset + (mesh.dynamic ? normalBytes : 0),upload});
                cursor += upload;
            };
            for (auto* mesh : added) write(*mesh, true);
            if (!repack)
                for (auto* mesh : updated) write(*mesh, false);
            if (mapped) normalPatchUpload->Unmap(0, nullptr);
            FlushPatches(normalBuffer.Get());
            if (normalPatchCapacity > (8u << 20))
            {
                staging.push_back(std::move(normalPatchUpload));
                normalPatchCapacity = 0;
            }
            LARGE_INTEGER end{};
            QueryPerformanceCounter(&end);
            const auto elapsed = uint64_t(end.QuadPart - begin.QuadPart);
            maxAttributeTicks = (std::max)(maxAttributeTicks,elapsed);
            if (grow || repack) maxResizeTicks = (std::max)(maxResizeTicks,elapsed);
        }

        void ReportMemory(LogFunction log, uint64_t now)
        {
            auto bytes = [](const ComPtr<ID3D12Resource>& r) -> uint64_t
            {
                return r ? (r->GetDesc().Width + 65535) & ~uint64_t(65535) : 0;
            };
            const auto scratch = bytes(topScratch) + bytes(subsetScratch) + bytes(bottomScratch) + bytes(dynamicScratch);
            const auto tables = bytes(top) + bytes(metaBuffer) + bytes(subsets[0]) + bytes(subsets[1]) + bytes(shadowTop) + bytes(compactInstances);
            auto uploads = bytes(sceneUploadRing) + bytes(normalPatchUpload) + bytes(dynamicUpload) + bytes(instances) + bytes(metaUpload);
            uint64_t transient = 0;
            for (const auto& r : staging) transient += bytes(r);
            for (const auto& p : spare)
            {
                uploads += bytes(p.instances) + bytes(p.metaUpload) + bytes(p.dynamicUpload) + bytes(p.normalPatchUpload);
                for (const auto& r : p.staging) transient += bytes(r);
            }
            const auto texMem = bytes(texturePool) + atlasBytes + (textures.allocated - sharedTextureBytes);
            if (backgroundBytes && !ReleaseBusy()) backgroundBytes = 0;
            const auto pending = pendingReleaseBytes + backgroundBytes;
            const auto total = residentBytes + meshPool.bytes + texMem + normalCapacityBytes + scratch + tables + uploads + transient + pending;
            peakBytes = (std::max)(peakBytes, total);
            if (!sampleStart) sampleStart = now;
            if (now < nextLog) return;
            if (scratchBuilds || meshPoolHits || meshPoolMisses)
                log("DXR mesh pool: %u reused, %u created, %.2f MiB idle, %u scratch wraps for %u builds",
                    meshPoolHits,meshPoolMisses,meshPool.bytes/1048576.,scratchWraps,scratchBuilds);
            meshPoolHits = meshPoolMisses = scratchWraps = scratchBuilds = 0;
            if (backgroundBatches || releaseFallbacks)
                log("DXR background retirements: %u batches, %u resources, %.1f MiB in flight, %u launch fallbacks",
                    backgroundBatches,backgroundResources,backgroundBytes/1048576.,releaseFallbacks);
            backgroundBatches = backgroundResources = releaseFallbacks = 0;
            if (textures.unknown || pendingUnknown)
                log("DXR texture allocation size missing for %u textures, scene estimate incomplete",textures.unknown+pendingUnknown);
            if (scatterBatches || directCopies)
                log("DXR scatter: %u patches in %u dispatches, %u direct copies, pipeline unavailable %u",
                    scatterCopies,scatterBatches,directCopies,unsigned(scatterFailed));
            scatterBatches = scatterCopies = directCopies = 0;
            if (ringGeometryUploads || stagedGeometryUploads)
                log("DXR BLAS uploads: %u in scene ring, %u temporary buffers",ringGeometryUploads,stagedGeometryUploads);
            ringGeometryUploads = stagedGeometryUploads = 0;
            if (blasSizes.queries || blasSizes.hits)
                log("DXR indexed BLAS sizing: %u driver queries, %u cache hits",blasSizes.queries,blasSizes.hits);
            blasSizes.queries = blasSizes.hits = 0;
            if (failedTextureUploads)
            {
                log("DXR texture upload failures: %u slots cleared",failedTextureUploads);
                failedTextureUploads = 0;
            }
            constexpr double mib = 1048576.0;
            const double seconds = double(now - sampleStart) * 0.001;
            log("DXR scene buffers MiB (estimated, includes uploads): %.1f peak %.1f, BLAS %.1f textures %.1f attributes %.1f TLAS/meta %.1f scratch %.1f uploads %.1f transient %.1f pending release %.1f, attribute copies %.1f MiB, repacks %u, evictions %.1f/s",
                total/mib, peakBytes/mib, residentBytes/mib, texMem/mib, normalCapacityBytes/mib, tables/mib,
                scratch/mib, uploads/mib, transient/mib, pending/mib, attributeUploads/mib, repacks, seconds > 0 ? evictions/seconds : 0.0);
            LARGE_INTEGER hz{};
            if (QueryPerformanceFrequency(&hz) && buildCount)
                log("DXR scene CPU (including previous build fence): %u builds, avg %.3f ms, max %.3f ms",
                    buildCount, 1000.0 * buildTicks / hz.QuadPart / buildCount, 1000.0 * maxBuildTicks / hz.QuadPart);
            if (buildCount && hz.QuadPart)
            {
                const double ms = 1000.0 / hz.QuadPart;
                const auto& s = slowest;
                if (textureBatches)
                    log("DXR texture streaming: %u batches (%u background), %u allocations, %u cache hits, %.2f MiB shared, "
                        "%u async resident, %u fallbacks, %.3f ms/batch prep (%.3f allocation), %.3f main prep wait, %.3f record",
                        textureBatches,workerBatches,streaming.created,streaming.hits,sharedTextureBytes/mib,
                        streaming.paged,streaming.fallback,streaming.prepare*ms/textureBatches,streaming.create*ms/textureBatches,
                        streaming.join*ms/textureBatches,streaming.copy*ms/textureBatches);
                if (lowered || restored)
                    log("DXR texture priority requests: %u low, %u normal, driver enabled %u",lowered,restored,unsigned(prioritySupported));
                auto span = [ms](LARGE_INTEGER a, LARGE_INTEGER b) { return (b.QuadPart - a.QuadPart) * ms; };
                log("DXR slowest scene CPU frame %u ms: packet %.3f (wait %.3f), release %.3f (%u resources), residency %.3f, textures %.3f (%u KiB), "
                    "geometry %.3f (%u new, %u refits), instances %.3f, TLAS and submit %.3f",
                    s.frame, span(s.begin,s.packet), s.wait*ms, span(s.packet,s.reclaimed), s.releases, span(s.reclaimed,s.residency),
                    span(s.residency,s.textures)+s.texture.late*ms, s.textureBytes/1024,
                    span(s.textures,s.geometry)-s.texture.late*ms, s.meshes,
                    s.refits, span(s.geometry,s.instances), span(s.instances,s.end));
                if (s.textureBytes)
                    log("DXR texture CPU frame %u: %s prepare %.3f ms (create %.3f), main wait or inline %.3f, "
                        "record %.3f, created %u, reused %u, paged %u, fallback %u",s.frame,
                        s.texture.background ? "worker" : "inline",s.texture.prepare*ms,s.texture.create*ms,
                        s.texture.join*ms,s.texture.copy*ms,s.texture.created,s.texture.hits,s.texture.paged,s.texture.fallback);
                if (s.meshes)
                    log("DXR BLAS results frame %u: %u buffers created in %.3f ms, %u allocations avoided by packing",
                        s.frame,s.allocations.created,s.allocations.ticks*ms,s.allocations.sharedRanges);
                if (s.allocations.skinCreated || s.allocations.skinReused)
                    log("DXR skin buffers frame %u: %u created, %u reused, %.3f ms to acquire",
                        s.frame,s.allocations.skinCreated,s.allocations.skinReused,s.allocations.skinTicks*ms);
                log("DXR scene allocator wait %.3f ms/build, TLAS %u rebuilds, %u updates, %u unchanged",
                    ms * waitTicks / buildCount, rebuilt, updated, skipped);
            }
            if (maxAttributeTicks && hz.QuadPart)
                log("DXR attributes: %u GPU migrations, %.1f MiB copied, CPU max %.3f ms, resize or repack max %.3f ms",
                    attributeGrows,migratedBytes/mib,1000.0*maxAttributeTicks/hz.QuadPart,1000.0*maxResizeTicks/hz.QuadPart);
            maxAttributeTicks = maxResizeTicks = migratedBytes = attributeGrows = 0;
            log("DXR specialised TLAS instances: panes %u, emitters %u, shadows %u (0 uses scene), GPU gather %u", subsetCounts[0], subsetCounts[1], shadowCount, unsigned(gpuLists));
            if (buildCount)
                log("DXR scene upload per build: metadata %.1f KiB in %.1f spans, instances %.1f KiB, %.1f changed rows, %.1f unchanged rows copied",
                    double(metaBytes)/1024/buildCount, double(metaCopies)/buildCount, double(instanceBytes)/1024/buildCount,
                    double(metaChanged)/buildCount, double(metaBytes/sizeof(InstanceMeta)-metaChanged)/buildCount);
            log("DXR subset reuse: %u prefix packets, %u TLAS builds avoided, main instances %u/%u (chunked %u, %zu chunks), %u GPU offset tables reused",
                prefixPackets, reusedStructures, worldCount ? worldCount : placedInstances, placedInstances,
                lastChunkedCount, staticChunks.size(), reusedIndices);
            log("DXR TLAS work: %u compact world updates avoided, %u GPU gathers avoided, %u shadow refits",
                skippedWorld, skippedGathers, shadowUpdates);
            reusedIndices = reusedStructures = skippedWorld = skippedGathers = shadowUpdates = 0;
            log("DXR scene slots: %llu/%llu retained, %u full packets reused static tail",
                matchedSlots, examinedSlots, staticReuses);
            if (staticMeshes.requests)
                log("DXR static mesh lookups: %llu/%llu served from the packet cache",
                    staticMeshes.hits,staticMeshes.requests);
            staticMeshes.hits = staticMeshes.requests = 0;
            if (shiftedTails) log("DXR scene reused %u static permutations after prefix resize",shiftedTails);
            matchedSlots = examinedSlots = staticReuses = shiftedTails = 0;
            log("DXR TLAS decisions: %u full packet updates, %u size rebuilds, %u high churn rebuilds",
                fullRefits,sizeRebuilds,churnRebuilds);
            log("DXR TLAS compact: %u layout switches, %u compact size rebuilds, %u compact updates, %u with count changes",
                layoutSwitches,compactResizes,compactRefits,compactCountRefits);
            layoutSwitches = compactResizes = compactRefits = compactCountRefits = 0;
            log("DXR TLAS packing: %u packets with gaps, %u pins, %u missing BLAS, %u tail fills, %u high churn rebuilds with gaps, %u retained capacity updates",
                gapPackets,pinnedSlots,missingSlots,slotFills,gapChurn,capacityRefits);
            gapPackets = pinnedSlots = missingSlots = slotFills = gapChurn = capacityRefits = 0;
            fullRefits = sizeRebuilds = churnRebuilds = 0;
            if (visibilityBuilds || visibilityHits)
                log("DXR static visibility: %u rebuilds, %u reused grids", visibilityBuilds, visibilityHits);
            visibilityBuilds = visibilityHits = 0;
            if (emitterRebuilds || emitterHits)
                log("DXR emitter geometry: %u rebuilds, %u full packets reused", emitterRebuilds, emitterHits);
            emitterRebuilds = emitterHits = 0;
            metaBytes = metaCopies = metaChanged = instanceBytes = 0;
            prefixPackets = 0;
            if (updatedPoses || reusedPoses || unweightedChanges)
                log("DXR dynamic BLAS: %u refits, %u unchanged poses reused, %u unused bone changes skipped, %u merged, %u upload maps avoided",
                    updatedPoses, reusedPoses, unweightedChanges, mergedPoses, skippedPoseMaps);
            updatedPoses = reusedPoses = unweightedChanges = mergedPoses = skippedPoseMaps = 0;
            if (sharedPaletteBytes)
                log("DXR shared pose uploads saved %.2f MiB",sharedPaletteBytes/mib);
            sharedPaletteBytes = 0;
            if (skippedStaging || skippedTransitions)
                log("DXR pose copies: %.2f MiB staging ranges omitted, %llu transitions avoided",
                    skippedStaging/mib, skippedTransitions);
            skippedStaging = skippedTransitions = 0;
            if (gpuSamples)
                log("DXR scene GPU over %u packets: uploads and BLAS %.3f ms, TLAS %.3f ms", gpuSamples,
                    1000.0 * blasTicks / gpuHz / gpuSamples, 1000.0 * tlasTicks / gpuHz / gpuSamples);
            waitTicks = blasTicks = tlasTicks = 0;
            gpuSamples = rebuilt = updated = skipped = 0;
            buildTicks = maxBuildTicks = buildCount = 0;
            streaming = {};
            textureBatches = workerBatches = lowered = restored = 0;
            sampleStart = now;
            attributeUploads = repacks = evictions = 0;
        }

        // Only detached ownership crosses threads.
        struct DrainedScene
        {
            decltype(bindlessTextures) textures;
            decltype(retired) resources;
            decltype(staging) uploads;
            decltype(bottoms) meshes;
        };

        bool DeferDrainedScene(LogFunction log, uint64_t headroom)
        {
            if (!releaseJob) return false;
            if (textures.unknown || pendingUnknown) return false;
            const auto bytes = residentBytes + (textures.allocated - sharedTextureBytes) + normalCapacityBytes + pendingReleaseBytes;
            if (!CanDeferSceneRelease(headroom,bytes,ReleaseBusy())) return false;
            try
            {
                backgroundBytes = 0;
                auto old = std::make_unique<DrainedScene>();
                old->meshes.swap(bottoms);
                old->uploads.swap(staging);
                old->resources.swap(retired);
                for (uint32_t i = 0; i < Protocol::MaxBindlessTextures; ++i)
                    old->textures[i].swap(bindlessTextures[i]);
                *releaseJob = std::async(std::launch::async, [old = std::move(old), log, epoch = sceneEpoch]() mutable
                {
                    const auto start = GetTickCount64();
                    old.reset();
                    log("DXR scene background release epoch %u in %llu ms", epoch, GetTickCount64()-start);
                });
                return true;
            }
            catch (const std::exception& e)
            {
                // Allocation failed before the swap, or launching the task
                // destroyed its capture inline. The normal clears handle both.
                log("DXR scene synchronous release fallback: %s", e.what());
                return false;
            }
        }

        void ResetSceneContents(LogFunction log, uint64_t headroom)
        {
            const auto start = GetTickCount64();
            Check(queue->Signal(fence.Get(), ++fenceValue), "could not signal DXR scene reset");
            WaitForSceneFence(fenceValue);
            const auto drained = GetTickCount64();
            const bool rotate = (shared->Frame.Flags & Protocol::ReflectionFlags::AsyncBuild) != 0;
            unsigned retained = 0;
            for (auto& p : spare)
            {
                if (rotate && p.allocator)
                {
                    p.ResetForScene();
                    ++retained;
                }
                else p = {};
            }
            // Preserve the ring permutation even if only one spare exists.
            // A newly allocated second spare still receives slot two.
            if (!retained) packetIndex = nextPacket = 0;
            singlePacket = false;
            packetDone = revision = currentRevision = fullRevision = 0;
            for (auto& trace : buildTrace) trace = {};
            blockRevision.fill(0);
            tailRevision.fill(0);
            tailsOnly = false;
            subsetRevision = uploadedSubsetRevision = 0;
            previousDescs.clear();
            previousMeshes.clear();
            slotOrder.clear();
            slotKeys.clear();
            slotPositions.clear();
            staticPacket.clear();
            previousDynamicCount = 0;
            previousStaticPins = 0;
            staticGridValid = false;
            signs.clear();
            emitterInputs.clear();
            emitters.clear();
            ++emitterRevision;
            drift = 0;
            log("DXR scene: discarding %zu meshes (%.1f MiB geometry) and %u texture slots (%.1f MiB allocated) from the previous scene",
                bottoms.size(), residentBytes / 1048576.0, textures.count, (textures.allocated - sharedTextureBytes) / 1048576.0);
            const auto detailStart = GetTickCount64();
            descriptorMeshes.BeginPacket(0);
            ResetDetail();
            const auto detailDone = GetTickCount64();
            // Scene and detail queues are drained. Keep descriptor
            // invalidation and all epoch bookkeeping on the submission thread.
            const bool deferred = DeferDrainedScene(log,headroom);
            bottoms.clear();
            opacitySlots.clear();
            staging.clear();
            retired.clear();
            meshPool.Clear();
            meshPoolHits = meshPoolMisses = scratchWraps = scratchBuilds = 0;
            pendingReleaseBytes = pendingUnknown = 0;
            const auto geometryDone = GetTickCount64();
            for (uint32_t bi = 0; bi < Protocol::MaxBindlessTextures; ++bi)
            {
                // Deferred release has already moved the resources. The view
                // format still identifies every slot that needs a null SRV.
                if (bindlessFormats[bi] == DXGI_FORMAT_UNKNOWN) continue;
                bindlessTextures[bi].reset();
                bindlessFormats[bi] = DXGI_FORMAT_UNKNOWN;
                bindlessVersions.Mark(bi);
            }
            const auto texturesDone = GetTickCount64();
            frameCompactCount = 0;
            residentBytes = residentStorefrontBytes = 0;
            placedInstances = placedStorefronts = placedEmissive = 0;
            tlasPoolSize = 0;
            subsetCounts[0] = subsetCounts[1] = shadowCount = worldCount = shadowRefits = 0;
            gpuLists = false;
            textures.Clear();
            sharedTextureBytes = 0;
            contents.Clear();
            normalBuffer.Reset();
            holes.clear();
            normalWords = 0;
            normalCapacityBytes = 0;
            bottomScratch.Reset();
            staticChunks.clear();
            chunkScratch.Reset();
            chunkedDescs.clear();
            staticChunkable.clear();
            chunkScratchCapacity = 0;
            lastPlacedDynamic = chunkedDynamicCount = lastChunkedCount = 0;
            chunkedValid = false;
            dynamicUpload.Reset();
            dynamicScratch.Reset();
            normalPatchUpload.Reset();
            dynamicUploadCapacity = dynamicScratchCapacity = normalPatchCapacity = 0;
            buildTick = refits = 0;
            pressure = false;
            lastTransforms.clear();
            for (auto& group : reflectors) group.clear();
            media.fill(false);
            lodTransitions.fill(false);
            emissionControls.Begin(false);
            footprints.clear();
            fixedReceivers.valid=false;
            gridCached = false;
            residentMeta.clear();
            const auto done = GetTickCount64();
            log("DXR scene reset %llu ms (fences %llu, packets %llu, detail %llu, geometry %llu, textures %llu, other %llu, deferred %u, retained spares %u)",
                done-start,drained-start,detailStart-drained,detailDone-detailStart,geometryDone-detailDone,
                texturesDone-geometryDone,done-texturesDone,unsigned(deferred),retained);
        }

        // A static mesh ID identifies immutable local triangles for the
        // lifetime of the scene. Strength and animation are sampled separately.
        void RefreshEmitters(bool changed)
        {
            if (emitterInputs.size() != signs.size())
            {
                emitterInputs.resize(signs.size());
                changed = true;
            }
            if (!changed)
            {
                ++emitterHits;
                return;
            }
            ++emitterRevision;
            ++emitterRebuilds;
            emitters.clear();
            for (size_t i = 0; i < signs.size(); ++i)
            {
                auto& box = signs[i];
                const auto& input = emitterInputs[i];
                box.firstTriangle = emitters.size();
                box.triangleCount = 0;
                if (!input.triangles) continue;
                for (const auto& local : bottoms.at(input.id).emitters)
                {
                    EmitterTriangle world{};
                    for (int a = 0; a < 3; ++a)
                    {
                        const auto& m = input.transform[a];
                        world.p[a] = m[3];
                        for (int k = 0; k < 3; ++k)
                        {
                            world.p[a] += m[k] * local.p[k];
                            world.u[a] += m[k] * local.u[k];
                            world.v[a] += m[k] * local.v[k];
                        }
                    }
                    const float area = world.Area();
                    if (std::isfinite(area) && area > 0.001f) emitters.push_back(world);
                }
                box.triangleCount = emitters.size() - box.firstTriangle;
            }
        }

        unsigned lastSubsetPaths = ~0u;

        uint32_t Build(bool warmingUp, BuildStages& stages, UpdateGroups* changedGroups, uint64_t releaseHeadroom)
        {
            if (shared->GeometryBytes > Protocol::GeometryCapacity || shared->InstanceCount > Protocol::MaxInstances ||
                shared->DynamicCount > shared->InstanceCount)
                throw std::runtime_error("invalid scene payload size");
            // Avoid compiling the optional gather pipeline on the recording
            // thread while the driver is still creating the initial DXR PSOs.
            const auto disabled = shared->Frame.Fx.DisabledOptimizations |
                (warmingUp ? Protocol::PerfDisable::GpuGather : 0u);
            auto options = Protocol::AccelerationOptions::Read(shared->Frame);
            options.stableTop = options.stableTop && stableTopSupported;
            const bool sparse = !(disabled & Protocol::PerfDisable::SparseUploads);
            paging.Retire();
            if (!sparse) BeginPacket();
            // Read only CPU mirrors until the upload packet is actually needed.
            // Decode once, before the allocator wait. Packet storage stays valid
            // until the host receives the acknowledgement for this build.
            textureUploads.clear();
            for (size_t pos = 0; pos < shared->TextureBytes;)
            {
                Protocol::TextureUpload upload;
                if (!Protocol::ReadTexture(*shared,blasBudgetMiB,pos,upload))
                    throw std::runtime_error("invalid DXR texture record");
                textureUploads.push_back(upload);
            }
            // The future is destroyed before its borrowed batch, even when
            // malformed geometry or a device error interrupts recording.
            TextureBatch batchTextures;
            std::future<void> preparing;
            const bool cacheTextures = !(disabled & Protocol::PerfDisable::TextureLookups);
            if (textureUploads.size() >= 4 && sparse)
            {
                try
                {
                    preparing = std::async(std::launch::async,[this,&batchTextures,cacheTextures,mips = !mipFailed]
                    {
                        batchTextures.stats.background = true;
                        PrepareTextures(batchTextures,cacheTextures,mips);
                    });
                }
                catch (const std::system_error&) {} // Submit inline if a worker is unavailable.
            }
            poses.Begin();
            meshUploads.clear();
            updatedBottoms.clear();
            {
                size_t scan = 0;
                while (scan < shared->GeometryBytes)
                {
                    Protocol::Geometry mesh;
                    const uint8_t* payload;
                    if (!Protocol::ReadGeometry(*shared,scan,mesh,payload))
                        throw std::runtime_error("invalid DXR geometry record");
                    if (!(mesh.Flags & Protocol::GeometryFlags::VertexUpdate))
                        meshUploads.push_back({mesh,payload});
                    else if (auto it = bottoms.find(mesh.Id); it != bottoms.end())
                    {
                        auto& b = it->second;
                        if (b.dynamic && b.vertices == mesh.Vertices && b.vertexBuffer && b.indexBuffer)
                            poses.Queue(b,mesh,payload);
                    }
                    else
                    {
                        // Fold a same-packet pose into the initial skin dispatch.
                        // Never refit a newly built BLAS with unreserved scratch.
                        for (auto& upload : meshUploads)
                        {
                            const auto& bind = upload.mesh;
                            if (bind.Id != mesh.Id) continue;
                            if ((bind.Flags & Protocol::GeometryFlags::Dynamic) && bind.Vertices == mesh.Vertices &&
                                bind.Reserved == mesh.Reserved && !((bind.Flags ^ mesh.Flags) & Protocol::GeometryFlags::Deform))
                                upload.palette = payload;
                            break;
                        }
                    }
                }
            }
            const bool hasNewMeshes = !meshUploads.empty();

            // Only scan all instances for BLAS eviction on membership changes or periodically.
            std::optional<std::unordered_set<uint64_t>> used;
            bool evicted = false;
            uint64_t retiredBytes = 0;
            uint64_t retiredStorefrontBytes = 0;
            ++buildTick;
            const auto limit = pressure ? 75u : 90u;
            pressure = rejectedMeshes || residentBytes * 100 >= uint64_t(blasBudgetMiB) * (1ull << 20) * limit ||
                residentStorefrontBytes * 100 >= uint64_t(Protocol::StorefrontBlasBudgetBytes) * limit;
            // A full packet can drop a skinned BLAS. Never reuse that pose on its return.
            const bool scanInstances = hasNewMeshes || !shared->MotionOnly || buildTick % 120 == 0;
            const bool indexMeshes = !(disabled & Protocol::PerfDisable::MeshMembership);
            if (scanInstances)
            {
                if (indexMeshes) meshIndex.Reset(shared->InstanceCount);
                else used.emplace().reserve(bottoms.size() + 256);
                for (uint32_t i = 0; i < shared->InstanceCount; ++i)
                {
                    const auto id = shared->Instances[i].Id;
                    if (indexMeshes) meshIndex.Insert(InstanceIndex::Hash(id, 0), i);
                    else used->insert(id);
                }
            }
            auto inUse = [&](uint64_t id)
            {
                if (!indexMeshes) return used->contains(id);
                return meshIndex.Find(InstanceIndex::Hash(id, 0), false, [&](size_t i)
                    { return shared->Instances[i].Id == id; }) != InstanceIndex::Missing;
            };
            // Every pointer retained by the plan must survive the eviction loop.
            // Throttle dynamic BLAS refits for distant peds/vehicles (already posed at least once):
            // full rate within 25 m, half rate 25..55 m, quarter rate beyond 55 m.
            std::unordered_map<uint64_t, float> dynamicMinDistSq;
            if (!poses.jobs.empty() && !(disabled & Protocol::PerfDisable::PoseCopies))
            {
                const float ex = shared->Frame.EyePosition[0];
                const float ey = shared->Frame.EyePosition[1];
                const float ez = shared->Frame.EyePosition[2];
                dynamicMinDistSq.reserve(shared->DynamicCount);
                for (uint32_t i = 0; i < shared->DynamicCount; ++i)
                {
                    const auto& inst = shared->Instances[i];
                    const float dx = inst.Transform[0][3] - ex;
                    const float dy = inst.Transform[1][3] - ey;
                    const float dz = inst.Transform[2][3] - ez;
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    auto [it, inserted] = dynamicMinDistSq.emplace(inst.Id, d2);
                    if (!inserted && d2 < it->second) it->second = d2;
                }
            }
            const float poseTolerance = (disabled & Protocol::PerfDisable::PoseCopies) ? 0.f : 0.002f;
            poses.Prepare(options.weightedPoses,
                [&](uint64_t id)
                {
                    if (scanInstances && !inUse(id)) return false;
                    if (!dynamicMinDistSq.empty())
                    {
                        if (auto bIt = bottoms.find(id); bIt != bottoms.end() && !bIt->second.pose.empty())
                        {
                            if (auto dIt = dynamicMinDistSq.find(id); dIt != dynamicMinDistSq.end())
                            {
                                const float d2 = dIt->second;
                                if (d2 > 55.f * 55.f)
                                    return ((buildTick + static_cast<uint32_t>(id)) & 3u) == 0u;
                                if (d2 > 25.f * 25.f)
                                    return ((buildTick + static_cast<uint32_t>(id)) & 1u) == 0u;
                            }
                        }
                    }
                    return true;
                },
                !(disabled & Protocol::PerfDisable::PoseCopies),
                poseTolerance);
            const auto totalDynUploadBytes = poses.uploadBytes;
            const auto totalDynScratchBytes = poses.scratchBytes;
            reusedPoses += poses.unchanged;
            unweightedChanges += poses.unweighted;
            mergedPoses += poses.replaced;
            if (poses.jobs.empty() && (poses.unchanged || poses.unweighted)) ++skippedPoseMaps;
            // Overlap packet validation and membership lookup with the previous
            // GPU submission. Wait before touching staging or command allocators.
            if (sparse) BeginPacket();
            QueryPerformanceCounter(&stages.packet);
            // Drop borrowed pointers before either mesh pool can evict entries.
            descriptorMeshes.BeginPacket(0);
            stages.releases = ReclaimRetired(releaseHeadroom);
            QueryPerformanceCounter(&stages.reclaimed);
            bool staticChunksEvicted = false;
            if (scanInstances)
            {
                const size_t beforeEvict = bottoms.size();
                std::vector<uint64_t> evictedStaticMeshes;
                for (auto it = bottoms.begin(); it != bottoms.end();)
                {
                    auto& bottom = it->second;
                    if (inUse(it->first))
                    {
                        bottom.unusedSince = 0;
                        ++it;
                        continue;
                    }
                    if (!bottom.unusedSince) bottom.unusedSince = buildTick;
                    if (!pressure && !bottom.dynamic && buildTick - bottom.unusedSince < 600)
                    {
                        ++it;
                        continue;
                    }
                    retiredBytes += bottom.bytes;
                    if (bottom.storefront)
                        retiredStorefrontBytes += bottom.bytes;
                    // This build's fence follows earlier Evaluate calls on the direct queue. Count
                    // these allocations against admission for this batch while they are still alive.
                    // The BLAS estimate already includes both dynamic buffers.
                    RetireResource(std::move(bottom.result),bottom.bytes,
                        bottom.dynamic ? MeshBuffer::Result : MeshBuffer::None,
                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
                    if (bottom.dynamic)
                    {
                        RetireResource(std::move(bottom.vertexBuffer),0,MeshBuffer::Vertices,bottom.vertexState);
                        RetireResource(std::move(bottom.indexBuffer),0,MeshBuffer::Bind,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    if (bottom.staticGeom)
                    {
                        evictedStaticMeshes.push_back(it->first);
                        RetireResource(std::move(bottom.staticGeom),0,MeshBuffer::None,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    FreeWords(bottom.triangleOffset, bottom.Words());
                    ++evictions;
                    ForgetDetailAsset(it->first);
                    it = bottoms.erase(it);
                }
                evicted = bottoms.size() != beforeEvict;
                if (!evictedStaticMeshes.empty())
                {
                    std::sort(evictedStaticMeshes.begin(), evictedStaticMeshes.end());
                    staticChunksEvicted = EvictStaticChunks(evictedStaticMeshes);
                }
            }
            evicted |= TrimDetail();
            QueryPerformanceCounter(&stages.residency);
            Check(allocator->Reset(), "could not reset scene allocator");
            Check(list->Reset(allocator.Get(), nullptr), "could not reset scene list");
            frameCompactCount = 0;

            const UINT queryBase = packetIndex * TimestampsPerPacket;
            if (buildQueries) list->EndQuery(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
            Barrier(nullptr);
            // A cold packet can have no placed geometry. Its atlas still
            // needs the copy and transition before a later packet samples it.
            const bool atlasUpload = UploadAtlas();
            staticTexturesChanged = false;
            const auto finishTextures = [&]
            {
                if (textureUploads.empty()) return;
                LARGE_INTEGER start{}, ready{}, done{};
                QueryPerformanceCounter(&start);
                if (preparing.valid()) preparing.get();
                else PrepareTextures(batchTextures,cacheTextures,!mipFailed);
                QueryPerformanceCounter(&ready);
                UploadTextures(batchTextures);
                QueryPerformanceCounter(&done);
                stages.texture = batchTextures.stats;
                stages.texture.join = ready.QuadPart-start.QuadPart;
                stages.texture.copy = done.QuadPart-ready.QuadPart;
            };
            // Hardware opacity builds need the new coverage words. Other
            // devices can record refits and BLAS while textures are prepared.
            const bool lateTextures = preparing.valid() && !hardwareOpacity;
            if (!lateTextures) finishTextures();
            else EnsureSceneUploadRing();
            QueryPerformanceCounter(&stages.textures);
            opacitySlots.clear();
            if (hardwareOpacity && hasNewMeshes)
                for (uint32_t i=shared->DynamicCount;i<shared->InstanceCount;++i)
                {
                    const auto& inst=shared->Instances[i];
                    const uint32_t slot=inst.DiffuseTextureSlot;
                    if (textures.Find(slot) &&
                        !(inst.Surface & (Protocol::SurfaceFlags::Opaque|Protocol::SurfaceFlags::LodTransition)) &&
                        !(inst.Flags & (Protocol::InstanceFlags::Layer|Protocol::InstanceFlags::ThinGlass)))
                        opacitySlots.try_emplace(inst.Id,slot);
                }

            uint8_t* dynMapped = nullptr;
            if (totalDynUploadBytes > 0)
            {
                if (!dynamicUpload || totalDynUploadBytes > dynamicUploadCapacity)
                {
                    if (dynamicUpload)
                        staging.push_back(std::move(dynamicUpload));
                    dynamicUploadCapacity = ((std::max)(totalDynUploadBytes, (std::max)(dynamicUploadCapacity * 2, uint64_t(4ull << 20))) + 65535) & ~uint64_t(65535);
                    dynamicUpload = Buffer(dynamicUploadCapacity, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrDynPoseUpload");
                }
                if (!dynamicScratch || totalDynScratchBytes > dynamicScratchCapacity)
                {
                    if (dynamicScratch)
                        staging.push_back(std::move(dynamicScratch));
                    dynamicScratchCapacity = ((std::max)(totalDynScratchBytes, (std::max)(dynamicScratchCapacity * 2, uint64_t(4ull << 20))) + 65535) & ~uint64_t(65535);
                    dynamicScratch = Buffer(dynamicScratchCapacity, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                const D3D12_RANGE noRead{ 0, 0 };
                void* mapped = nullptr;
                Check(dynamicUpload->Map(0, &noRead, &mapped), "could not map dynamic vertex upload");
                dynMapped = static_cast<uint8_t*>(mapped);
            }

            uint32_t newBottoms = 0;
            std::vector<Bottom*> added;
            shared->MeshResultCount = 0;
            rejectedMeshes = 0;
            skinDispatches.clear();
            const auto poseBase = poses.jobs.empty() ? 0 : dynamicUpload->GetGPUVirtualAddress();
            const auto scratchBase = poses.jobs.empty() ? 0 : dynamicScratch->GetGPUVirtualAddress();
            for (const auto& job : poses.jobs)
            {
                auto& bottom = *job.target;
                if (job.copy) std::memcpy(dynMapped + job.offset,job.palette,job.bones * 48u);
                else sharedPaletteBytes += job.bones * 48u;
                skinDispatches.push_back({bottom.skin,bottom.vertexBuffer.Get(),
                    poseBase+job.offset,bottom.vertices,bottom.indices,
                    job.deform ? 0u : job.bones,bottom.poseFlags | Bottom::Refit,bottom.vertexState});
            }
            const bool batch = skinDispatches.size() > 1 && !(disabled & Protocol::PerfDisable::PoseCopies);
            const auto batchState = batch ? SkinBatch(skinDispatches.data(),skinDispatches.size()) :
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            for (size_t i = 0; i < poses.jobs.size(); ++i)
            {
                const auto& job = poses.jobs[i];
                auto& bottom = *job.target;
                bottom.vertexState = batch ? batchState : SkinBatch(&skinDispatches[i],1);
                UpdateBottom(bottom,scratchBase + job.scratchOffset);
                bottom.pose.assign(job.palette,job.palette + job.bones * 48u);
                bottom.deform = job.deform;
                updatedBottoms.push_back(&bottom);
                ++updatedPoses;
            }
            std::optional<BlasBatch> results;
            for (const auto& upload : meshUploads)
            {
                const auto& mesh = upload.mesh;
                if (!inUse(mesh.Id)) continue;
                if (shared->MeshResultCount == Protocol::MaxNewMeshes)
                    throw std::runtime_error("too many new scene meshes");
                uint32_t requiredBytes;
                bool resident = true;
                if (auto present = bottoms.find(mesh.Id); present != bottoms.end())
                    requiredBytes = static_cast<uint32_t>(present->second.bytes);
                else
                {
                    if (!results) results.emplace();
                    resident = BuildBottom(upload,requiredBytes,&*results);
                    if (resident) added.push_back(&bottoms.at(mesh.Id));
                    newBottoms += resident;
                    rejectedMeshes += !resident;
                }
                shared->MeshResults[shared->MeshResultCount++] = { mesh.Id, requiredBytes, resident ? 1u : 0u };
            }
            if (results) stages.allocations = results->allocations;
            residentBytes -= retiredBytes;
            residentStorefrontBytes -= retiredStorefrontBytes;
            if (dynMapped)
                dynamicUpload->Unmap(0, nullptr);
            if (newBottoms || !updatedBottoms.empty())
                Barrier(nullptr);

            if (lateTextures)
            {
                finishTextures();
                stages.texture.late = stages.texture.join + stages.texture.copy;
            }
            const size_t baseAdded = added.size();
            PrepareDetail(added);
            const bool pageUpload = added.size()!=baseAdded;
            UploadAttributes(added, updatedBottoms, releaseHeadroom);
            QueryPerformanceCounter(&stages.geometry);

            void* mapped = nullptr;
            void* metaMapped = nullptr;
            const D3D12_RANGE noRead{ 0, 0 };
            // Upload-only requests have no TLAS slot. A pinned static suffix can
            // still be reused if its input is identical and the prefix is dense.
            const auto dynamic = detail.dynamic;
            const auto total = detail.active ? uint32_t(detail.expanded.size()) : shared->InstanceCount;
            sceneInput = detail.active ? detail.expanded.data() : shared->Instances;
            // All mesh uploads and evictions for this packet are complete.
            descriptorMeshes.BeginPacket(dynamic);
            const auto resolveMesh = [&](uint32_t i) -> Bottom*
            {
                const auto& inst = sceneInput[i];
                if (inst.ResidencyOnly()) return nullptr;
                const auto role = detail.active ? detail.roles[i] : 0;
                const bool page = role == 1 || role == 2;
                auto& pool = page ? detail.pages : bottoms;
                auto lookup = [&] {
                    const auto found = pool.find(inst.Id);
                    return found == pool.end() ? nullptr : &found->second;
                };
                if (indexMeshes && i >= dynamic && !page)
                    return staticMeshes.Find(inst.Id,lookup);
                return lookup();
            };
            // Feedback can change topology even on a producer motion packet.
            const bool canonical = !(RasterDisabled() & Protocol::RasterDisable::DetailKeys);
            const bool sameKeys = canonical==canonicalDetail;
            canonicalDetail = canonical;
            const bool sameLayout = detail.layout==detail.previousLayout;
            const bool motionPacket = sameKeys && shared->MotionOnly && sameLayout;
            const auto* fixed = sceneInput + dynamic;
            StaticTailMatch tail;
            const auto compareTail = [&] {
                return staticPacket.size() == total-dynamic &&
                    (total == dynamic || !std::memcmp(staticPacket.data(),fixed,(total-dynamic)*sizeof(*fixed)));
            };
            const bool pinnedTail = previousStaticPins && previousDynamicCount == dynamic &&
                previousDescs.size() == total && placedInstances + previousStaticPins == total &&
                staticPacket.size() == total-dynamic &&
                (motionPacket || tail.Matches(compareTail));
            const bool comparable = previousDescs.size() == total && !residentMeta.empty() &&
                (placedInstances == total || pinnedTail);
            // Compaction can move a BLAS without changing its mesh ID. A
            // texture delta can invalidate coverage without changing a slot.
            const bool sameOrdering = options.stableSlots == !slotOrder.empty();
            const bool motion = motionPacket && sameOrdering && !evicted && !staticTexturesChanged && !newBottoms && !pageUpload &&
                dynamic <= total && comparable && previousDynamicCount == dynamic &&
                descriptorMeshes.Dense(resolveMesh);
            const bool ordered = options.stableSlots;
            staticReject = unsigned(!shared->MotionOnly) | (unsigned(!sameLayout)<<1) |
                (unsigned(evicted)<<2) | (unsigned(staticTexturesChanged)<<3) |
                (unsigned(newBottoms!=0)<<4) | (unsigned(pageUpload)<<5) |
                (unsigned(!comparable)<<6) | (unsigned(previousDynamicCount!=dynamic)<<7) |
                (unsigned(!sameOrdering || !sameKeys)<<8);
            bool reuseStatic = motion;
            bool reuseFootprints = false;
            bool geometryChanged = false;
            if (!motion)
            {
                const auto oldSize = uint32_t(slotOrder.size());
                // Texture uploads may invalidate metadata without changing
                // any input slots. Keep the permutation in that case too.
                // Moving actors can change the prefix length without changing the world.
                geometryChanged = !tail.Matches(compareTail);
                const bool sameTail = ordered && oldSize == total && previousDynamicCount == dynamic &&
                    total > dynamic && !geometryChanged;
                reuseStatic = sameKeys && sameTail && comparable && !newBottoms && !pageUpload && !staticTexturesChanged && !evicted &&
                    !(disabled & (Protocol::PerfDisable::StableVisibility | Protocol::PerfDisable::EmitterGeometry)) &&
                    descriptorMeshes.Dense(resolveMesh);
                if (ordered)
                {
                    const bool movedTail = !geometryChanged && dynamic != previousDynamicCount &&
                        total > dynamic && oldSize == previousDynamicCount + (total-dynamic) &&
                        !(disabled & Protocol::PerfDisable::StableVisibility);
                    if (movedTail)
                    {
                        // Footprints are independent of slot IDs and actor order.
                        // Recheck descriptors and material bindings even on a hit.
                        reuseFootprints = sameKeys && sameLayout && !staticTexturesChanged &&
                            !newBottoms && !pageUpload && !evicted && placedInstances + previousStaticPins == oldSize;
                        MoveWorldSlots(slotOrder,slotKeys,previousDynamicCount,dynamic);
                        slotPositions.resize(total);
                        ++shiftedTails;
                    }
                    else
                    {
                        slotOrder.resize(total);
                        slotKeys.resize(total);
                        slotPositions.resize(total);
                    }
                    assigned.resize(total);
                    OrderRange(0,dynamic,0,(std::min)(previousDynamicCount,oldSize),false);
                    if (reuseStatic) ++staticReuses;
                    if (!sameTail && !movedTail)
                    {
                        OrderRange(dynamic,total,previousDynamicCount,oldSize,true);
                        // Group static instances by 96 m world cell and chunkability so rigid-opaque meshes
                        // in the same block occupy contiguous residentMeta slots for chunk BLASes.
                        if (total > dynamic + 8)
                        {
                            struct CellSortKey { int32_t x, y; uint8_t group; };
                            std::vector<CellSortKey> cellKeys(total);
                            for (uint32_t k = dynamic; k < total; ++k)
                            {
                                const uint32_t idx = slotOrder[k];
                                const auto& item = sceneInput[idx];
                                uint8_t group = 0u;
                                if ((item.Flags & (Protocol::InstanceFlags::StaticArchitecture | Protocol::InstanceFlags::StaticProp)) != 0 &&
                                    (item.Surface & Protocol::SurfaceFlags::LodTransition) == 0 &&
                                    !item.PlanarReflector() && !Protocol::ClosedMedium(item) &&
                                    TopPlan::SurfaceMask(item.Flags) == 1u &&
                                    RenderScene::BasisDeterminant(item.Transform[0], item.Transform[1], item.Transform[2]) >= 0.0f)
                                {
                                    auto bIt = bottoms.find(item.Id);
                                    if (bIt != bottoms.end() && bIt->second.rigidOpaque && bIt->second.staticGeom &&
                                        !bIt->second.storefront && !bIt->second.emissive && !bIt->second.cutout)
                                        group = item.CameraVisible() ? 2u : 1u;
                                }
                                cellKeys[idx] = {
                                    int32_t(std::floor(item.Transform[0][3] / 96.f)),
                                    int32_t(std::floor(item.Transform[1][3] / 96.f)),
                                    group
                                };
                            }
                            std::stable_sort(slotOrder.begin() + dynamic, slotOrder.begin() + total,
                                [&](uint32_t a, uint32_t b)
                                {
                                    const auto& ka = cellKeys[a];
                                    const auto& kb = cellKeys[b];
                                    if (ka.x != kb.x) return ka.x < kb.x;
                                    if (ka.y != kb.y) return ka.y < kb.y;
                                    return ka.group < kb.group;
                                });
                            for (uint32_t k = dynamic; k < total; ++k)
                            {
                                const auto& item = sceneInput[slotOrder[k]];
                                slotKeys[k] = SlotKey{ item.Id, item.Owner, SlotLocation(item) };
                                slotPositions[k] = SlotPosition(item);
                            }
                        }
                        staticPacket.assign(fixed,fixed+(total-dynamic));
                    }
                }
                else
                {
                    slotOrder.clear();
                    slotKeys.clear();
                    slotPositions.clear();
                    staticPacket.clear();
                }
            }
            previousDynamicCount = dynamic;
            ++revision;
            queryBoxes[1].clear();
            size_t staticBoxes = 0, signCount = 0;
            bool emittersChanged = (disabled & Protocol::PerfDisable::EmitterGeometry) != 0;
            if (!reuseStatic)
            {
                if (disabled & Protocol::PerfDisable::StableVisibility) staticGridValid = false;
                glassBounds[0].clear();
                fullRevision = revision;
                previousStaticPins = 0;
                previousDescs.resize(total);
                previousMeshes.resize(total);
                staticChunkable.assign(total, 0u);
            }
            uint32_t changed = 0, changedMasks = 0;
            uint32_t poseMasks = 0;
            for (const auto* bottom : updatedBottoms) poseMasks |= bottom->instanceMasks;
            bool membershipChanged = !comparable;
            if (!comparable) subsetBlocks.fill(SubsetBlock{});
            float travel = 0, motionSum = 0;
            uint32_t replacements = 0;
            // Stable slots give direct access to the previous transform on motion packets.
            // Only reconstruct an identity lookup when membership changes.
            const bool indexed = !(disabled & Protocol::PerfDisable::InstanceIndex);
            const bool consecutive = motionFrames.Consecutive(shared->Frame.FrameIndex);
            std::map<TransformKey, size_t> previousSlots;
            if (!motion && consecutive && dynamic)
            {
                if (indexed)
                {
                    transformIndex.Reset(lastTransforms.size());
                    for (size_t j = lastTransforms.size(); j-- > 0;)
                    {
                        const auto& old = lastTransforms[j];
                        if (old.Owner) transformIndex.Insert(InstanceIndex::Hash(old.Id, old.Owner), j);
                    }
                }
                else
                    for (size_t j = 0; j < lastTransforms.size(); ++j)
                        if (lastTransforms[j].Owner)
                            previousSlots.emplace(TransformKey{lastTransforms[j].Id, lastTransforms[j].Owner}, j);
            }
            const size_t known = residentMeta.size();
            if (known < total) residentMeta.resize(total);
            MetadataUpdates updates;
            uint32_t placed = 0;
            uint32_t placedDynamic = 0;
            uint32_t storefronts = 0;
            uint32_t emissives = 0;
            reflectors[1].clear();
            media[1] = false;
            lodTransitions[1] = false;
            if (!reuseStatic)
            {
                reflectors[0].clear();
                media[0] = false;
                lodTransitions[0] = false;
                staticStorefronts = staticEmissives = 0;
                if (!reuseFootprints)
                {
                    staticTextures.reset();
                    footprints.clear();
                    fixedReceivers.valid=false;
                    gridCached = false;
                }
            }
            glassBounds[1].clear();
            emissionControls.Begin(reuseStatic);
            const auto writeCount = reuseStatic ? dynamic : total;
            if (indexMeshes && writeCount > dynamic)
                staticMeshes.BeginPacket(writeCount-dynamic);
            // Reuse of the static suffix requires a fully resident dynamic
            // prefix. Otherwise process both ranges together, keeping the
            // input index for history and the dense ID for shader metadata.
            const bool preserveSlots = ordered && stableTopSupported;
            DescriptorSlots slots(writeCount,preserveSlots);
            uint32_t slotNumber;
            while (slots.Next(placed,slotNumber))
            {
                const uint32_t i = slotOrder.empty() ? slotNumber : slotOrder[slotNumber];
                const auto& instance = sceneInput[i];
                auto* mesh = descriptorMeshes.Get(i,resolveMesh);
                if (!mesh)
                {
                    if (instance.ResidencyOnly())
                    {
                        ++pinnedSlots;
                        if (i >= dynamic) ++previousStaticPins;
                    }
                    else ++missingSlots;
                    continue;
                }
                const auto role = detail.active ? detail.roles[i] : 0;
                const bool page = role==1 || role==2;
                auto& bottom = *mesh;
                // Cull tiny/medium distant static non-emissive/non-glass props from the TLAS to keep BVH shallow.
                float staticDistSq = 0.f;
                if (i >= dynamic && !bottom.dynamic && !bottom.storefront && !bottom.emissive &&
                    !(instance.Flags & (Protocol::InstanceFlags::ThinTransmissive | Protocol::InstanceFlags::Emissive |
                        Protocol::InstanceFlags::EmissiveOnly | Protocol::InstanceFlags::ThinGlass | Protocol::InstanceFlags::Layer)) &&
                    !instance.PlanarReflector() && !instance.ResidencyOnly())
                {
                    const float ex = shared->Frame.EyePosition[0];
                    const float ey = shared->Frame.EyePosition[1];
                    const float ez = shared->Frame.EyePosition[2];
                    const float lx = 0.5f * (bottom.bounds[0][0] + bottom.bounds[1][0]);
                    const float ly = 0.5f * (bottom.bounds[0][1] + bottom.bounds[1][1]);
                    const float lz = 0.5f * (bottom.bounds[0][2] + bottom.bounds[1][2]);
                    const float hx = 0.5f * (bottom.bounds[1][0] - bottom.bounds[0][0]);
                    const float hy = 0.5f * (bottom.bounds[1][1] - bottom.bounds[0][1]);
                    const float hz = 0.5f * (bottom.bounds[1][2] - bottom.bounds[0][2]);
                    const auto& tm = instance.Transform;
                    const float wx = tm[0][0] * lx + tm[0][1] * ly + tm[0][2] * lz + tm[0][3] - ex;
                    const float wy = tm[1][0] * lx + tm[1][1] * ly + tm[1][2] * lz + tm[1][3] - ey;
                    const float wz = tm[2][0] * lx + tm[2][1] * ly + tm[2][2] * lz + tm[2][3] - ez;
                    staticDistSq = wx * wx + wy * wy + wz * wz;
                    if (staticDistSq > 35.f * 35.f)
                    {
                        const float sx = tm[0][0] * tm[0][0] + tm[1][0] * tm[1][0] + tm[2][0] * tm[2][0];
                        const float sy = tm[0][1] * tm[0][1] + tm[1][1] * tm[1][1] + tm[2][1] * tm[2][1];
                        const float sz = tm[0][2] * tm[0][2] + tm[1][2] * tm[1][2] + tm[2][2] * tm[2][2];
                        const float radiusSq = hx * hx * sx + hy * hy * sy + hz * hz * sz;
                        if (radiusSq < 0.65f * 0.65f ||
                            (staticDistSq > 70.f * 70.f && radiusSq < 1.4f * 1.4f) ||
                            (staticDistSq > 110.f * 110.f && radiusSq < 3.5f * 3.5f))
                        {
                            ++previousStaticPins;
                            continue;
                        }
                    }
                }
                if (preserveSlots && slotNumber != placed) ++slotFills;
                D3D12_RAYTRACING_INSTANCE_DESC desc{};
                std::memcpy(desc.Transform, instance.Transform, sizeof(desc.Transform));
                desc.InstanceID = placed;
                desc.InstanceContributionToHitGroupIndex = TopPlan::HitAttributes(i < dynamic, instance.Flags, instance.Surface);
                const bool storefront = (instance.Flags & Protocol::InstanceFlags::ThinTransmissive) != 0;
                const bool emissive = (instance.Flags & Protocol::InstanceFlags::Emissive) != 0;
                const bool emissiveOnly = (instance.Flags & Protocol::InstanceFlags::EmissiveOnly) != 0;
                emissives += emissive;
                if (i >= dynamic)
                {
                    staticStorefronts += storefront;
                    staticEmissives += emissive;
                }
                // A normal-only page never replaces the parent's shadow geometry.
                // Keep one key for the unmodified placement. Displaced covers
                // still hash the actual geometry, including all page IDs.
                if (!reuseFootprints && i >= dynamic && !(canonical && role==1))
                {
                    auto physical = instance;
                    if (canonical && role==3) physical.SetCameraVisible(true);
                    auto& box = footprints.emplace_back();
                    box.keys = DxrReflections::StaticCasterRevisions(physical,bottom.cutout || bottom.emissive,
                        [&](uint32_t index) {
                            staticTextures.set(index);
                            return coverage[index].version;
                        });
                    for (int a=0; a<3; ++a)
                    {
                        const auto& m = desc.Transform[a];
                        box.lo[a] = box.hi[a] = m[3];
                        for (int k=0; k<3; ++k)
                        {
                            float u = m[k]*bottom.bounds[0][k], v = m[k]*bottom.bounds[1][k];
                            box.lo[a] += std::min(u,v);
                            box.hi[a] += std::max(u,v);
                        }
                    }
                }
                desc.InstanceMask = TopPlan::SurfaceMask(instance.Flags);
                if (instance.PlanarReflector())
                {
                    desc.InstanceMask = instance.CameraVisible() ? TopPlan::ReflectorMask : 0u;
                    if (desc.InstanceMask)
                    {
                        auto& pane = reflectors[i < dynamic].emplace_back();
                        std::memcpy(pane.Transform,desc.Transform,sizeof(pane.Transform));
                    }
                }
                else if (Protocol::ClosedMedium(instance))
                {
                    desc.InstanceMask = instance.CameraVisible() ? TopPlan::MediumMask : 0u;
                    if (desc.InstanceMask) media[i < dynamic] = true;
                }
                else if (page && detail.roles[i]==1) desc.InstanceMask = CameraMask;
                else if ((desc.InstanceMask & 1u) && instance.CameraVisible()) desc.InstanceMask |= CameraMask;
                storefronts += storefront;
                // A rigid pane may be in the motion packet. Refresh its box
                // with its transform. Deforming BLASes lack safe bind bounds
                // and deliberately fail the completeness check in ProjectGlass.
                if (storefront && !bottom.dynamic)
                {
                    auto& box = glassBounds[i < dynamic].emplace_back();
                    for (int j = 0; j < 8; ++j)
                        for (int r = 0; r < 3; ++r)
                        {
                            const auto& m = desc.Transform[r];
                            float x = m[3];
                            for (int k = 0; k < 3; ++k)
                                x += m[k] * bottom.bounds[(j >> k) & 1][k];
                            box.corners[j][r] = x;
                        }
                }
                if (storefront || emissive || bottom.cutout ||
                    (instance.Flags & (Protocol::InstanceFlags::StaticArchitecture | Protocol::InstanceFlags::StaticProp)) == 0)
                    desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                else
                {
                    // DXR evaluates triangle facing in object space, even with a mirrored instance transform.
                    const auto& rows = instance.Transform;
                    if (RenderScene::BasisDeterminant(rows[0],rows[1],rows[2]) < 0.0f)
                        desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE;
                }
                // A producer can reuse an opaque BLAS for a thin sheet. The
                // mixed world query must see the sheet as a candidate, never
                // commit it as the solid surface behind the refracted ray.
                const bool fading = (instance.Surface & Protocol::SurfaceFlags::LodTransition) != 0;
                if (fading) lodTransitions[i < dynamic] = true;
                if ((desc.InstanceMask & ThinPaneMask) || fading)
                    desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
                else if (i >= dynamic && bottom.cutout && staticDistSq > 45.f * 45.f)
                    desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
#ifdef FF_DXR_OMM
                const auto omm=bottom.opacitySlot;
                if (omm && (instance.DiffuseTextureSlot!=omm || coverage[omm-1].version!=bottom.opacityVersion ||
                    (instance.Surface & (Protocol::SurfaceFlags::Opaque|Protocol::SurfaceFlags::LodTransition)) ||
                    (instance.Flags & (Protocol::InstanceFlags::Layer|Protocol::InstanceFlags::ThinGlass))))
                    desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_DISABLE_OMMS;
#endif
                desc.AccelerationStructure = bottom.address;

                // A released allocation can be reused at the same GPU address.
                const bool replaced = placed < placedInstances && previousMeshes[placed] != instance.Id;
                // Recompute subset offsets when the actor count changes,
                // but upload only changed descriptors. An exposed slot may
                // contain padding in an older rotating buffer.
                const bool exposed = placed >= placedInstances;
                constexpr size_t matrixBytes = sizeof(desc.Transform);
                static_assert(matrixBytes == 48 && sizeof(desc) == matrixBytes + 16);
                auto transformChanged = exposed;
                if (!transformChanged && std::memcmp(previousDescs[placed].Transform,desc.Transform,matrixBytes) != 0)
                {
                    // Ignore sub-millimeter physics jitter on resting actors; keep previousDescs
                    // unchanged until cumulative motion crosses the threshold so drift cannot accrue.
                    constexpr float posTolerance = 0.001f;
                    constexpr float basisTolerance = 0.0005f;
                    for (int r = 0; r < 3 && !transformChanged; ++r)
                    {
                        if (std::abs(previousDescs[placed].Transform[r][3] - desc.Transform[r][3]) > posTolerance)
                        {
                            transformChanged = true;
                            break;
                        }
                        for (int c = 0; c < 3; ++c)
                        {
                            if (std::abs(previousDescs[placed].Transform[r][c] - desc.Transform[r][c]) > basisTolerance)
                            {
                                transformChanged = true;
                                break;
                            }
                        }
                    }
                }
                const bool tailChanged = exposed ||
                    std::memcmp(reinterpret_cast<const uint8_t*>(&previousDescs[placed])+matrixBytes,
                        reinterpret_cast<const uint8_t*>(&desc)+matrixBytes,sizeof(desc)-matrixBytes) != 0;
                const bool different = replaced || transformChanged || tailChanged;
                if (different)
                {
                    previousMeshes[placed] = instance.Id;
                    blockRevision[placed / DescsPerBlock] = revision;
                    if (tailChanged)
                        tailRevision[placed / DescsPerBlock] = revision;
                }
                // Even on a resize, compare overlapping descriptors for
                // churn. Avoid a second transform scan on unchanged rows.
                if (!comparable && options.stableTop && different && !exposed)
                {
                    const auto& old = previousDescs[placed];
                    bool farMove = false;
                    for (int axis = 0; axis < 3; ++axis)
                        farMove |= std::abs(old.Transform[axis][3] - desc.Transform[axis][3]) > 8.f;
                    replacements += farMove || replaced || old.AccelerationStructure != desc.AccelerationStructure;
                }
                if (comparable && different)
                {
                    ++changed;
                    const auto oldMask = previousDescs[placed].InstanceMask;
                    if (oldMask != desc.InstanceMask)
                    {
                        membershipChanged = true;
                        subsetBlocks[placed/64].Adjust(oldMask,-1);
                        subsetBlocks[placed/64].Adjust(desc.InstanceMask,1);
                    }
                    changedMasks |= oldMask | desc.InstanceMask;
                    float distance = 0;
                    for (int axis = 0; axis < 3; ++axis)
                        distance = std::max(distance, std::abs(previousDescs[placed].Transform[axis][3] - desc.Transform[axis][3]));
                    travel = std::max(travel,distance);
                    motionSum += std::min(distance,16.f);
                    replacements += replaced || distance > 8.f ||
                        previousDescs[placed].AccelerationStructure != desc.AccelerationStructure;
                }
                if (!comparable) subsetBlocks[placed/64].Adjust(desc.InstanceMask,1);
                if (different || (disabled & Protocol::PerfDisable::DescriptorBlocks))
                    previousDescs[placed] = desc;
                if (bottom.dynamic) bottom.instanceMasks |= desc.InstanceMask;
                const uint32_t slot = instance.DiffuseTextureSlot;
                const uint32_t texSlot = textures.Find(slot);
                if ((desc.InstanceMask & 4u) && texSlot && (instance.Flags & Protocol::MaterialTraits::ControlledEmitter))
                    emissionControls.Add(instance,coverage[texSlot-1].version,i < dynamic);
                InstanceMeta meta{};
                // Both pane masks share one conservative visibility grid.
                if (desc.InstanceMask & (PaneMask | 4u | 16u))
                {
                    auto box = i < dynamic ? *descriptorMeshes.MovingBounds(i,desc.Transform) :
                        WorldBounds(bottom,desc.Transform);
                    box.kind = (desc.InstanceMask & 16u) ? 2u : (desc.InstanceMask & PaneMask) ? 0u : 1u;
                    if (i < dynamic)
                        queryBoxes[1].push_back(box);
                    else
                    {
                        // Only the ordered static bounds and the grid origin
                        // determine the cached columns. Compare before replacing.
                        auto& boxes = queryBoxes[0];
                        if (staticBoxes == boxes.size())
                        {
                            boxes.push_back(box);
                            staticGridValid = false;
                        }
                        else if (!staticGridValid || !(boxes[staticBoxes] == box))
                        {
                            boxes[staticBoxes] = box;
                            staticGridValid = false;
                        }
                        ++staticBoxes;
                    }
                }
                const auto tris = bottom.indices / 3u;
                // Only propose emitters reachable by GatherEmission. A layer,
                // thin sheet or detail page can retain the material flag after
                // its instance mask has excluded it from the emitter TLAS.
                const auto band = instance.MaterialSlots & Protocol::EmissionBandMask;
                if (!motion && i >= dynamic && !bottom.dynamic && (desc.InstanceMask & 4u) && texSlot &&
                    !(instance.Flags & (Protocol::MaterialTraits::DynamicRigid | Protocol::MaterialTraits::DynamicSkinned |
                        Protocol::MaterialTraits::ControlledEmitter)) &&
                    !(emissiveOnly && band && band <= Protocol::MaxEmissionBands))
                {
                    SignBounds box{};
                    std::memcpy(&box.strength, &instance.Reserved, sizeof(float));
                    box.draw = instance.MaterialSlots >> 16;
                    box.texture = texSlot;
                    box.night = (instance.Flags & Protocol::InstanceFlags::TimeModulatedEmissive) != 0;
                    float r2 = 0;
                    for (int a = 0; a < 3; ++a)
                    {
                        const auto& m = desc.Transform[a];
                        box.center[a] = m[3];
                        for (int k = 0; k < 3; ++k)
                        {
                            const float lo = bottom.bounds[0][k], hi = bottom.bounds[1][k];
                            box.center[a] += m[k] * (lo + hi) * 0.5f;
                            box.extent[a] += std::abs(m[k]) * (hi - lo) * 0.5f;
                        }
                        r2 += box.extent[a] * box.extent[a];
                    }
                    box.radius = std::sqrt(r2);
                    if (box.radius >= 0.15f && box.radius <= 12.0f && std::isfinite(box.strength) && (box.strength > 0 || box.draw))
                    {
                        EmitterInput input{};
                        input.id = instance.Id;
                        std::memcpy(input.transform, desc.Transform, sizeof(input.transform));
                        input.triangles = !(instance.Flags & (Protocol::InstanceFlags::WindowPane | Protocol::InstanceFlags::AnimatedEmissive));
                        if (signCount == emitterInputs.size())
                        {
                            emitterInputs.push_back(input);
                            signs.push_back(box);
                            emittersChanged = true;
                        }
                        else
                        {
                            if (!(emitterInputs[signCount] == input))
                            {
                                emitterInputs[signCount] = input;
                                emittersChanged = true;
                            }
                            // Keep the current ranges until all transforms are checked.
                            box.firstTriangle = signs[signCount].firstTriangle;
                            box.triangleCount = signs[signCount].triangleCount;
                            signs[signCount] = box;
                        }
                        ++signCount;
                    }
                }
                meta.triangleOffset = bottom.triangleOffset;
                meta.uvOffset = meta.triangleOffset + bottom.NormalWords() + tris;
                const auto colourWords = Protocol::ColourWordsPerTriangle(bottom.sourceFlags);
                const bool visibility = colourWords == 1u && !emissive && !storefront && !instance.VertexTint() &&
                    !(instance.Flags & (Protocol::InstanceFlags::Layer | Protocol::InstanceFlags::ThinGlass)) &&
                    !(instance.Surface & (Protocol::SurfaceFlags::SecondUV | Protocol::SurfaceFlags::Livery |
                        Protocol::SurfaceFlags::DamageWeights | Protocol::SurfaceFlags::PbrMaps));
                meta.colorOffset = visibility || colourWords == 3u ? meta.uvOffset + tris * 3 : 0;
                meta.tangentOffset = bottom.tangents ? meta.uvOffset + tris * (3u + colourWords) : 0;
                if (bottom.poseFlags & Bottom::TangentPairs)
                    meta.tangentOffset = meta.triangleOffset + tris + ((bottom.poseFlags & Bottom::Corners) ? tris*3u : 0u);
                if (bottom.poseFlags & Bottom::Corners)
                    meta.normalOffset = meta.triangleOffset + tris;
                else if (bottom.smoothOffset)
                    meta.normalOffset = meta.uvOffset + bottom.smoothOffset;
                if (i < dynamic)
                {
                    // An unkeyed delta retains its packet slot. Do not match
                    // two copies of the same mesh just because their IDs agree.
                    meta.historyOwner = instance.Owner ? instance.Owner :
                        ((uint32_t(instance.Id ^ (instance.Id >> 32)) * 2654435761u) ^ (i+1u)) | 0x80000000u;
                    if ((bottom.poseFlags & Bottom::PoseDelta) && bottom.refitFrame == shared->Frame.FrameIndex)
                        meta.poseDeltaOffset = meta.triangleOffset + bottom.NormalWords() + bottom.poseIndices;
                }
                if (page)
                {
                    const float millimetres=bottom.deviation*Protocol::Detail::Scale(instance)*1000.f;
                    const uint32_t code=bottom.detailLevel<2 ? bottom.detailLevel :
                        bottom.detailLevel>=3 ? 10u+bottom.detailLevel :
                        2u+uint32_t((std::min)(10.f,millimetres*2.f));
                    meta.poseDeltaOffset=0x80000000u|code;
                }
                TouchTexture(texSlot);
                auto resident = [this](uint32_t id) {
                    if (!HasTexture(id)) return false;
                    TouchTexture(id);
                    return true;
                };
                // Emission flags and draw indices reuse both halves of MaterialSlots.
                meta.materialSlots = emissive ? instance.MaterialSlots :
                    Protocol::FilterTexturePair(instance.MaterialSlots,resident);
                meta.surface = instance.Surface;
                if (!bottom.cutout && !bottom.emissive && (meta.surface & Protocol::SurfaceFlags::LodTransition))
                    meta.surface |= Protocol::SurfaceFlags::Opaque;
                meta.layers = Protocol::FilterTexturePair(instance.Layers,resident);
                meta.tint = instance.Tint;
                // Rigid owner and skinned damage share the same metadata word.
                meta.damage = (instance.Flags & Protocol::InstanceFlags::DynamicRigid) ? instance.Owner : textures.Damage(instance.Damage);
                if (!(instance.Flags & Protocol::InstanceFlags::DynamicRigid)) TouchTexture(meta.damage & 65535u);
                // Articulation is consumed on the CPU. Reuse its bit for
                // the cover in both material queries and the packed G-buffer.
                constexpr uint32_t coverBit = 1u << 12;
                static_assert(coverBit == Protocol::InstanceFlags::ArticulatedPart);
                meta.extraFlags = instance.Flags & ~(0xffu | coverBit);
                if (instance.EmitterCover()) meta.extraFlags |= coverBit;
                // Keep masked layers identifiable even without a colour stream.
                if (instance.VertexTint() && (bottom.colors || (instance.Flags & Protocol::InstanceFlags::Layer)))
                    meta.extraFlags |= 2u;
                if (instance.CameraAlbedo()) meta.extraFlags |= 4u;
                if (visibility) meta.extraFlags |= MetaVertexVisibility;
                if (desc.InstanceMask & TopPlan::MediumMask) meta.extraFlags |= 8u;
                meta.blockerInfo = i >= dynamic && !bottom.dynamic &&
                    (instance.Flags & Protocol::InstanceFlags::StaticArchitecture) && !bottom.cutout;
                if (bottom.blockerOffset && (desc.InstanceMask & 1u) &&
                    !(instance.Surface & Protocol::SurfaceFlags::LodTransition))
                    meta.blockerInfo |= (meta.uvOffset + bottom.blockerOffset) << 1;
                // UV offsets are DWORD indices into a byte-address buffer.
                // Tag the format after deriving the untagged stream offsets.
                if (bottom.sourceFlags & Protocol::GeometryFlags::UnitUV) meta.uvOffset |= 0x80000000u;
                meta.albedoAndFlags = (instance.AlbedoRgb8 & 0x00ffffffu) | ((instance.Flags & 0xffu) << 24);
                meta.diffuseTexSlot = texSlot;
                // Tag packed finishes explicitly so a legacy mesh hash
                // can never decode as material parameters.
                const bool coating = Protocol::CanSetCoating(instance) && (instance.Reserved & 63u);
                if (coating) meta.extraFlags |= 1u;
                const bool maskedFinish = (meta.materialSlots >> 16) && instance.MaskedFinish();
                if (maskedFinish) meta.extraFlags |= 16u;
                meta.extraFlags |= instance.SpecularWeightExponent() << 5;
                meta.meshSlot = (coating || maskedFinish || emissive || (instance.Surface & Protocol::SurfaceFlags::Pbr) || (desc.InstanceMask & (ThinPaneMask | TopPlan::MediumMask | TopPlan::ReflectorMask))) ?
                    instance.Reserved : static_cast<uint32_t>((instance.Id ^ (instance.Id >> 32)) * 2654435761u);
                if ((instance.Owner || motion) && i < dynamic && consecutive)
                {
                    const auto matches = [&](size_t slotIndex)
                    {
                        const auto& old = lastTransforms[slotIndex];
                        return old.Id == instance.Id && old.Owner == instance.Owner;
                    };
                    size_t j = i;
                    if (!motion)
                    {
                        // Like map::emplace, retain the first transform for duplicate keys.
                        if (indexed) j = transformIndex.Find(InstanceIndex::Hash(instance.Id, instance.Owner), false, matches);
                        else
                        {
                            const auto old = previousSlots.find({ instance.Id, instance.Owner });
                            j = old == previousSlots.end() ? lastTransforms.size() : old->second;
                        }
                    }
                    if (j < lastTransforms.size() && matches(j))
                    {
                        const auto& previous = lastTransforms[j].Transform;
                        meta.motionKind = InstanceMotionKind(instance.Transform,previous,meta.poseDeltaOffset);
                        if (meta.motionKind == MotionReproject)
                            std::memcpy(meta.previous,previous,sizeof(meta.previous));
                    }
                }
                // A slot exposed after a shrink can still have valid metadata
                // even though its previous descriptor is gone or masked.
                const bool rowChanged = placed >= known || meta.Changed(residentMeta[placed],exposed ?
                    std::memcmp(residentMeta[placed].current,instance.Transform,matrixBytes) != 0 : transformChanged);
                if (rowChanged)
                {
                    std::memcpy(meta.current,instance.Transform,matrixBytes);
                    residentMeta[placed] = meta;
                    updates.Mark(placed,sparse);
                }
                if (changedGroups)
                {
                    const uint32_t kind=instance.Flags&15u;
                    auto& g=(*changedGroups)[kind ? std::bit_width(kind)-1u : 4u];
                    ++g.instances;
                    g.triangles+=bottom.indices/3u;
                    g.moving+=i<dynamic;
                    g.pages+=page;
                    g.dirty+=rowChanged;
                    g.stationary += meta.motionKind == MotionStationary;
                }
                if (i < dynamic) ++placedDynamic;
                if (placed < staticChunkable.size())
                    staticChunkable[placed] = (i >= dynamic && bottom.rigidOpaque && bottom.staticGeom &&
                        (desc.InstanceMask == 1u || desc.InstanceMask == (1u | CameraMask)) &&
                        desc.InstanceContributionToHitGroupIndex == 0u &&
                        desc.Flags == 0u && !fading && !page) ? uint8_t(desc.InstanceMask) : 0u;
                ++placed;
            }
            if (!reuseStatic) lastPlacedDynamic = placedDynamic;
            else placedDynamic = lastPlacedDynamic;
            UpdateTexturePriorities(!reuseStatic);
            if (!reuseStatic)
            {
                signs.resize(signCount);
                RefreshEmitters(emittersChanged);
            }
            if (!reuseStatic && staticBoxes < queryBoxes[0].size())
            {
                queryBoxes[0].resize(staticBoxes);
                staticGridValid = false;
            }
            lastTransforms.assign(sceneInput, sceneInput + (std::min)(dynamic, total));
            QueryPerformanceCounter(&stages.instances);
            const bool gaps = placed < writeCount;
            gapPackets += gaps;
            const uint32_t count = reuseStatic ? placedInstances : placed;
            // Some requested BLAS may not be resident on a full packet.
            if (comparable)
                for (uint32_t i = count; i < placedInstances; ++i)
                    subsetBlocks[i/64].Adjust(previousDescs[i].InstanceMask,-1);
            // Stable packing marks displaced rows above. Padding is written
            // separately, and a slot that becomes live again is always
            // marked exposed, including on older rotating upload buffers.
            if (!preserveSlots && comparable && count != placedInstances)
            {
                blockRevision.fill(revision);
                tailRevision.fill(revision);
            }
            // A full packet can change textures or metadata alone. An identical
            // descriptor list and unchanged BLAS leave every TLAS valid.
            const auto nextMode = (disabled & (Protocol::PerfDisable::Subsets |
                Protocol::PerfDisable::GpuGather | Protocol::PerfDisable::ShadowTop | Protocol::PerfDisable::ReuseSubsets)) |
                (options.compactWorld ? 0u : FullWorld) | (options.stableTop ? StableTop : 0u);
            const bool dirty = !comparable || (!sparse && !motion) || count != placedInstances || changed ||
                !updatedBottoms.empty() || nextMode != subsetMode;
            membershipChanged |= count != placedInstances || nextMode != subsetMode ||
                (nextMode & Protocol::PerfDisable::ReuseSubsets) != 0;
            if (membershipChanged) ++subsetRevision;
            subsetMode = nextMode;
            subsetsDisabled = (subsetMode & Protocol::PerfDisable::Subsets) != 0;
            const auto priorWorldCount = worldCount;
            const auto priorShadowCount = shadowCount;
            const bool stableTop = options.stableTop && !warmingUp;
            const uint32_t fullCapacity = TopPlan::Capacity(count,stableTop,
                priorWorldCount ? 0u : tlasPoolSize);
            // A compact main list and its subsets reside in GPU memory across
            // packet rotation. Pose-only refits do not need the upload heap.
            const bool residentLists = gpuLists && worldCount && !membershipChanged && !changed;
            if (!count)
            {
                subsetCounts[0] = subsetCounts[1] = shadowCount = worldCount = shadowRefits = 0;
                gpuLists = false;
                tlasPoolSize = 0;
            }
            else if (dirty && !residentLists)
            {
                Check(instances->Map(0, &noRead, &mapped), "could not map scene instances");
                auto* descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(mapped);
                // GPU lists store block offsets. A matching packet can use them
                // with fresh transforms. CPU lists contain full descriptors.
                if (gpuLists && uploadedSubsetRevision == subsetRevision && subsetRevision)
                    ++reusedIndices;
                else
                {
                    GatherSubsets(descs,count);
                    uploadedSubsetRevision = gpuLists ? subsetRevision : 0;
                    instanceBytes += gpuLists ? 16ull*((count+63)/64) :
                        uint64_t(subsetCounts[0]+subsetCounts[1])*sizeof(*descs);
                }
                UploadDescriptors(descs,count,dynamic,reuseStatic,
                    !(disabled & Protocol::PerfDisable::DescriptorBlocks));
                if (!worldCount && count < fullCapacity)
                {
                    // Masked descriptors must still refer to a live BLAS:
                    // inactive (null) entries cannot become active on refit.
                    // Subsets, shader metadata and draw counts use count.
                    auto pad = previousDescs[0];
                    pad.InstanceMask = 0;
                    std::fill(descs+count,descs+fullCapacity,pad);
                    instanceBytes += uint64_t(fullCapacity-count)*sizeof(pad);
                }
                instances->Unmap(0, nullptr);
            }
            uint64_t dirtyBytes = 0;
            if (updates.copies)
            {
                Check(metaUpload->Map(0, &noRead, &metaMapped), "could not map instance metadata upload");
                auto* metaDst = static_cast<InstanceMeta*>(metaMapped);
                for (const auto& [start,end] : updates)
                {
                    const size_t size = (end-start)*sizeof(InstanceMeta);
                    std::memcpy(metaDst+start, residentMeta.data()+start, size);
                    dirtyBytes += size;
                }
                const D3D12_RANGE written{updates.ranges[0].start*sizeof(InstanceMeta),
                    updates.ranges[updates.copies-1].end*sizeof(InstanceMeta)};
                metaUpload->Unmap(0, &written);
                metaBytes += dirtyBytes;
                metaCopies += updates.copies;
                metaChanged += updates.changed;
            }
            if (reuseStatic)
            {
                ++prefixPackets;
                placed = placedInstances;
                storefronts += staticStorefronts;
                emissives += staticEmissives;
            }
            if (dirtyBytes)
            {
                for (const auto& [start,end] : updates)
                {
                    const uint64_t offsetBytes = uint64_t(start)*sizeof(InstanceMeta);
                    patches.push_back({metaUpload.Get(),offsetBytes,offsetBytes,uint64_t(end-start)*sizeof(InstanceMeta)});
                }
                FlushPatches(metaBuffer.Get());
            }
            if (frameCompactCount > 0 && compactInfoGpu && compactInfoReadback)
            {
                Barrier(compactInfoGpu.Get());
                Transition(compactInfoGpu.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->CopyBufferRegion(compactInfoReadback.Get(), 0, compactInfoGpu.Get(), 0,
                    uint64_t(frameCompactCount) * sizeof(uint64_t));
                Transition(compactInfoGpu.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (buildQueries) list->EndQuery(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);
            const bool layoutChanged = membershipChanged || priorWorldCount != worldCount ||
                priorShadowCount != shadowCount;
            const UINT nextSize = worldCount ? TopPlan::Capacity(worldCount,stableTop,
                priorWorldCount ? tlasPoolSize : 0u) : fullCapacity;
            const TopPlan plan(layoutChanged,changedMasks,poseMasks);
            const bool buildMain = dirty && plan.Main(worldCount != 0);
            if (placed && !buildMain)
            {
                ++skipped;
                if (dirty) ++skippedWorld;
            }
            UINT gatherMask = 0;
            if (placed && dirty && gpuLists)
            {
                const UINT active = (subsetCounts[0] ? TopPlan::Panes : 0u) |
                    (subsetCounts[1] ? TopPlan::Emitters : 0u) | (shadowCount ? TopPlan::Shadows : 0u) |
                    (worldCount ? TopPlan::World : 0u);
                gatherMask = active & plan.gather;
                if (gatherMask) CompactInstances(placed,gatherMask,nextSize);
                else ++skippedGathers;
            }
            const char* mainAction = "skip";
            bool refitShadow = false;
            // Build or update chunked multi-geometry static BLASes for the main TLAS.
            // Rigid-opaque static runs (8..128 meshes in the same 96 m cell) collapse into
            // a single TLAS instance with InstanceContributionToHitGroupIndex = 2u.
            uint32_t chunksBuilt = 0;
            bool chunksChanged = false;
            if (placed > 0)
            {
                if (reuseStatic && chunkedValid && chunkedDynamicCount == placedDynamic &&
                    chunkedDescs.size() >= placedDynamic)
                {
                    if (placedDynamic > 0)
                        std::memcpy(chunkedDescs.data(), previousDescs.data(),
                            size_t(placedDynamic) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
                }
                else
                {
                    chunkedDescs.clear();
                    chunkedDescs.reserve(placedDynamic + (count > placedDynamic ? (count - placedDynamic) / 4 + 64 : 0));
                    for (uint32_t k = 0; k < placedDynamic; ++k)
                        chunkedDescs.push_back(previousDescs[k]);
                    bool allBuilt = true;
                    constexpr uint32_t MaxChunksPerFrame = 4u;
                    constexpr uint32_t MinChunkSize = 8u;
                    constexpr uint32_t MaxChunkSize = 64u;
                    uint32_t s = placedDynamic;
                    while (s < count)
                    {
                        const uint8_t mask = s < staticChunkable.size() ? staticChunkable[s] : 0u;
                        if (!mask)
                        {
                            chunkedDescs.push_back(previousDescs[s++]);
                            continue;
                        }
                        const int32_t cx = int32_t(std::floor(previousDescs[s].Transform[0][3] / 96.f));
                        const int32_t cy = int32_t(std::floor(previousDescs[s].Transform[1][3] / 96.f));
                        uint32_t e = s + 1;
                        while (e < count && e < staticChunkable.size() && staticChunkable[e] == mask && (e - s) < MaxChunkSize)
                        {
                            const int32_t nx = int32_t(std::floor(previousDescs[e].Transform[0][3] / 96.f));
                            const int32_t ny = int32_t(std::floor(previousDescs[e].Transform[1][3] / 96.f));
                            if (nx != cx || ny != cy) break;
                            ++e;
                        }
                        const uint32_t len = e - s;
                        if (len < MinChunkSize)
                        {
                            for (uint32_t k = s; k < e; ++k) chunkedDescs.push_back(previousDescs[k]);
                            s = e;
                            continue;
                        }
                        uint64_t hash = 14695981039346656037ull;
                        auto mix = [&](uint64_t v) { hash ^= v; hash *= 1099511628211ull; };
                        mix(len);
                        for (uint32_t k = s; k < e; ++k)
                        {
                            mix(previousMeshes[k]);
                            uint32_t tx[12];
                            std::memcpy(tx, previousDescs[k].Transform, sizeof(tx));
                            for (int m = 0; m < 12; ++m) mix(tx[m]);
                        }
                        auto cIt = staticChunks.find(hash);
                        if (cIt == staticChunks.end() && chunksBuilt < MaxChunksPerFrame)
                        {
                            const auto txUpload = AllocateUpload<16>(uint64_t(len) * 48ull, L"DxrChunkTx", false);
                            std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
                            geoms.reserve(len);
                            bool ok = txUpload.data != nullptr;
                            for (uint32_t j = 0; ok && j < len; ++j)
                            {
                                const uint32_t k = s + j;
                                auto bIt = bottoms.find(previousMeshes[k]);
                                if (bIt == bottoms.end() || !bIt->second.staticGeom) { ok = false; break; }
                                const auto& b = bIt->second;
                                std::memcpy(txUpload.data + size_t(j) * 48u, previousDescs[k].Transform, 48u);
                                D3D12_RAYTRACING_GEOMETRY_DESC g{};
                                g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                                g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                                g.Triangles.Transform3x4 = txUpload.Address() + uint64_t(j) * 48ull;
                                g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                                g.Triangles.VertexCount = b.vertices;
                                g.Triangles.VertexBuffer = { b.staticGeom->GetGPUVirtualAddress(), 3u * sizeof(float) };
                                g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                                g.Triangles.IndexCount = b.indices;
                                g.Triangles.IndexBuffer = b.staticGeom->GetGPUVirtualAddress() + b.staticIndexOffset;
                                geoms.push_back(g);
                            }
                            txUpload.Finish();
                            if (ok && geoms.size() == len)
                            {
                                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC cb{};
                                cb.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                                cb.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
                                cb.Inputs.NumDescs = len;
                                cb.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                                cb.Inputs.pGeometryDescs = geoms.data();
                                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
                                device->GetRaytracingAccelerationStructurePrebuildInfo(&cb.Inputs, &info);
                                if (info.ResultDataMaxSizeInBytes && info.ScratchDataSizeInBytes)
                                {
                                    if (!chunkScratch || info.ScratchDataSizeInBytes > chunkScratchCapacity)
                                    {
                                        if (chunkScratch) staging.push_back(std::move(chunkScratch));
                                        chunkScratchCapacity = (std::max)(info.ScratchDataSizeInBytes, (std::max)(chunkScratchCapacity * 2, uint64_t(4ull << 20)));
                                        chunkScratch = Buffer(chunkScratchCapacity, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                    }
                                    else if (chunksBuilt > 0)
                                        Barrier(chunkScratch.Get());
                                    StaticChunk chunk{};
                                    chunk.bytes = info.ResultDataMaxSizeInBytes;
                                    chunk.count = len;
                                    chunk.lastUsedTick = buildTick;
                                    chunk.meshes.reserve(len);
                                    for (uint32_t j = 0; j < len; ++j) chunk.meshes.push_back(previousMeshes[s + j]);
                                    chunk.blas = Buffer(chunk.bytes, false,
                                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, L"DxrStaticChunkBlas");
                                    cb.DestAccelerationStructureData = chunk.blas->GetGPUVirtualAddress();
                                    cb.ScratchAccelerationStructureData = chunkScratch->GetGPUVirtualAddress();
                                    list->BuildRaytracingAccelerationStructure(&cb, 0, nullptr);
                                    cIt = staticChunks.emplace(hash, std::move(chunk)).first;
                                    ++chunksBuilt;
                                    chunksChanged = true;
                                }
                            }
                        }
                        if (cIt != staticChunks.end())
                        {
                            cIt->second.lastUsedTick = buildTick;
                            D3D12_RAYTRACING_INSTANCE_DESC cd{};
                            cd.Transform[0][0] = cd.Transform[1][1] = cd.Transform[2][2] = 1.f;
                            cd.InstanceID = s;
                            cd.InstanceMask = mask;
                            cd.InstanceContributionToHitGroupIndex = 2u; // ChunkedInstance
                            cd.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
                            cd.AccelerationStructure = cIt->second.blas->GetGPUVirtualAddress();
                            chunkedDescs.push_back(cd);
                        }
                        else
                        {
                            allBuilt = false;
                            for (uint32_t k = s; k < e; ++k) chunkedDescs.push_back(previousDescs[k]);
                        }
                        s = e;
                    }
                    if (chunksBuilt > 0) Barrier(nullptr);
                    chunkedDynamicCount = placedDynamic;
                    chunkedValid = allBuilt;
                    if (staticChunks.size() > 256)
                    {
                        for (auto it = staticChunks.begin(); it != staticChunks.end();)
                        {
                            if (buildTick - it->second.lastUsedTick > 60)
                            {
                                if (it->second.blas)
                                    RetireResource(std::move(it->second.blas), it->second.bytes, MeshBuffer::None,
                                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
                                it = staticChunks.erase(it);
                            }
                            else ++it;
                        }
                    }
                }
            }
            const bool useChunkedTop = !chunkedDescs.empty();
            const bool buildMainChunked = useChunkedTop && (buildMain || chunksChanged || chunkedDescs.size() != lastChunkedCount);
            if (placed && (buildMain || buildMainChunked))
            {
                D3D12_GPU_VIRTUAL_ADDRESS chunkedInstanceAddress = 0;
                if (useChunkedTop)
                {
                    const uint64_t needBytes = uint64_t(chunkedDescs.size()) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
                    const auto instUpload = AllocateUpload<16>(needBytes, L"DxrChunkInstances", false);
                    if (!instUpload.data) throw std::runtime_error("could not allocate chunked TLAS instances");
                    std::memcpy(instUpload.data, chunkedDescs.data(), size_t(needBytes));
                    instUpload.Finish();
                    chunkedInstanceAddress = instUpload.Address();
                }
                // A replacement across town should not force a global rebuild
                // for every streaming packet. Accumulate displacement over the
                // changed population and guard against mass replacements.
                const UINT previousSize = tlasPoolSize;
                // Membership changes force a fresh gather. Its masked tail
                // makes every slot up to NumDescs valid for a refit.
                const bool sameLayout = TopPlan::SameLayout(previousSize,nextSize,priorWorldCount,worldCount);
                const bool churn = TopPlan::HighChurn(placed,replacements,changed);
                drift += (stableTop ? motionSum / float(std::max(1u,changed)) : travel) +
                    float(changed + updatedBottoms.size()) / float(placed);
                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
                build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
                build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
                // Removed, unreferenced BLAS do not change the descriptor layout.
                // Keep the original descriptor count for PERFORM_UPDATE.
                // On RX 7600M XT (!stableTop), restrict refits strictly to motion packets.
                const bool canUpdate = useChunkedTop
                    ? ((stableTop ? reuseStatic : (motion && !membershipChanged)) &&
                        !chunksChanged && !staticChunksEvicted && chunkedDescs.size() == lastChunkedCount)
                    : (stableTop ? sameLayout && !churn :
                        motion && !membershipChanged && priorWorldCount == worldCount && previousSize == nextSize);
                if (canUpdate && drift < 32.0f && refits < 120)
                {
                    build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
                    build.SourceAccelerationStructureData = top->GetGPUVirtualAddress();
                    mainAction = "refit";
                    ++refits;
                    ++updated;
                    refitShadow = stableTop && !layoutChanged && changed <= shadowCount/2;
                    if (!motion) ++fullRefits;
                    if (worldCount)
                    {
                        ++compactRefits;
                        compactCountRefits += priorWorldCount != worldCount;
                    }
                    else if (nextSize > TopPlan::Capacity(count,stableTop)) ++capacityRefits;
                }
                else
                {
                    mainAction = "rebuild";
                    ++rebuilt;
                    if (previousSize && bool(priorWorldCount) != bool(worldCount)) ++layoutSwitches;
                    if (priorWorldCount && worldCount && previousSize != nextSize) ++compactResizes;
                    if (previousSize != nextSize) ++sizeRebuilds;
                    else if (churn)
                    {
                        ++churnRebuilds;
                        gapChurn += gaps;
                    }
                    drift = 0;
                    refits = 0;
                }
                tlasPoolSize = useChunkedTop ? uint32_t(chunkedDescs.size()) : nextSize;
                lastChunkedCount = useChunkedTop ? uint32_t(chunkedDescs.size()) : 0u;
                build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                build.Inputs.NumDescs = tlasPoolSize;
                build.Inputs.InstanceDescs = useChunkedTop
                    ? chunkedInstanceAddress
                    : (worldCount ? compactInstances->GetGPUVirtualAddress() + InstanceBytes : instances->GetGPUVirtualAddress());
                build.DestAccelerationStructureData = top->GetGPUVirtualAddress();
                build.ScratchAccelerationStructureData = topScratch->GetGPUVirtualAddress();
                list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
                Barrier(top.Get());
            }
            if (placed && dirty) BuildSubsets(plan.build,refitShadow);
            if (buildQueries)
            {
                list->EndQuery(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 2);
                list->ResolveQueryData(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase,
                    TimestampsPerPacket, buildResults.Get(), queryBase * sizeof(uint64_t));
            }
            Check(list->Close(), "could not close scene build");
            if (atlasUpload || pageUpload || (placed && (dirty || buildMainChunked)) || dirtyBytes || newBottoms ||
                !updatedBottoms.empty() || evicted || !textureUploads.empty() || chunksBuilt)
            {
                ID3D12CommandList* lists[] = { list.Get() };
                queue->ExecuteCommandLists(1, lists);
                Check(queue->Signal(fence.Get(), ++fenceValue), "could not signal scene build");
                packetDone = fenceValue;
                buildTrace[packetIndex] = { shared->Frame.FrameIndex, sceneEpoch, shared->Serial, traceWriter,
                    packetDone, newBottoms, uint32_t(updatedBottoms.size()), placed, tlasPoolSize,
                    subsetCounts[0], subsetCounts[1], shadowCount, gatherMask, mainAction };
            }
            motionFrames.Built(shared->Frame.FrameIndex);
            placedInstances = placed;
            placedStorefronts = storefronts;
            placedEmissive = emissives;
            shared->BuiltInstances = placed;
            shared->ResidentMeshes = static_cast<uint32_t>(bottoms.size());
            return newBottoms;
        }
    };
}
