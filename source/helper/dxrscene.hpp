#pragma once

#include <d3d12.h>
#include "dxr_Skin.h"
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
#include <map>
#include <iterator>
#include <cstring>
#include <stdexcept>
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
#include "dxrglassbounds.hpp"
#include "dxrlightbudget.hpp"
#include "dxrinstance.hlsli"
#include "dxremissionhistory.hpp"
#include "dxr_instance_index.hpp"
#include "surface_atlas.hpp"

// The ray scene is built in the helper's direct queue, before Evaluate. Like the FEAR renderer, new meshes get a
// BLAS once, and the TLAS is rebuilt when the list of instances changes. Per-triangle octahedral normals, packed
// half2 UVs, diffuse textures, and per-instance metadata are uploaded alongside the TLAS for DXR reflection shading.
namespace DxrScene
{
    namespace Protocol = RenderScene;
    using Microsoft::WRL::ComPtr;
    // Additional membership on ordinary world instances, shared by
    // primary ray queries and the indexed visibility pass.
    constexpr uint32_t CameraMask = 0x20u;
    using LogFunction = void (*)(const char*, ...);

    struct InstanceMeta
    {
        uint32_t triangleOffset; // word offset of packed normals
        uint32_t albedoAndFlags; // low 24 bits: 0xBBGGRR average tint, high 8 bits: Protocol::InstanceFlags
        uint32_t diffuseTexSlot; // 1-based slot in textureData table, 0 = none
        uint32_t meshSlot;       // mesh hash, packed PBR, coating or pane optics, or emissive multiplier bits
        uint32_t uvOffset, colorOffset, tangentOffset, materialSlots;
        float previous[3][4];
        // motionAndNormals bit 0 validates previous, bits 1..31 store the normal word offset.
        uint32_t motionFrame, motionAndNormals, blockerInfo, extraFlags; // bit 0 static building, remaining bits index opaque faces
        uint32_t surface, layers, tint, damage;
        float current[3][4]; // deferred hit material frame
        uint32_t historyOwner, poseDeltaOffset; // high bit tags a rigid detail page, never a pose address
    };
    static_assert(sizeof(InstanceMeta) == MetaStride);
    static_assert(offsetof(InstanceMeta, triangleOffset) == MetaTriangleOffset);
    static_assert(offsetof(InstanceMeta, albedoAndFlags) == MetaAlbedoAndFlags);
    static_assert(offsetof(InstanceMeta, diffuseTexSlot) == MetaDiffuseTexSlot);
    static_assert(offsetof(InstanceMeta, meshSlot) == MetaMeshSlot);
    static_assert(offsetof(InstanceMeta, uvOffset) == MetaUvOffset);
    static_assert(offsetof(InstanceMeta, colorOffset) == MetaColorOffset);
    static_assert(offsetof(InstanceMeta, tangentOffset) == MetaTangentOffset);
    static_assert(offsetof(InstanceMeta, materialSlots) == MetaMaterialSlots);
    static_assert(offsetof(InstanceMeta, previous) == MetaPrevious);
    static_assert(offsetof(InstanceMeta, motionFrame) == MetaMotionFrame);
    static_assert(offsetof(InstanceMeta, motionAndNormals) == MetaMotionAndNormals);
    static_assert(offsetof(InstanceMeta, blockerInfo) == MetaBlockerInfo);
    static_assert(offsetof(InstanceMeta, extraFlags) == MetaExtraFlags);
    static_assert(offsetof(InstanceMeta, surface) == MetaSurface);
    static_assert(offsetof(InstanceMeta, layers) == MetaLayers);
    static_assert(offsetof(InstanceMeta, tint) == MetaTint);
    static_assert(offsetof(InstanceMeta, damage) == MetaDamage);
    static_assert(offsetof(InstanceMeta, current) == MetaCurrent);
    static_assert(offsetof(InstanceMeta, historyOwner) == MetaHistoryOwner);
    static_assert(offsetof(InstanceMeta, poseDeltaOffset) == MetaPoseDeltaOffset);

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
        static constexpr uint64_t TextureHeaderBytes = uint64_t(Protocol::MaxTextureSlots) * 16;
        static constexpr uint64_t AtlasOffset = TextureHeaderBytes * 2;
        static constexpr uint64_t TextureTableBytes = AtlasOffset + SurfaceAtlas::Bytes;
        static_assert(SurfaceAtlas::SliceWords == 87296 && SurfaceAtlas::Count == 4);
        static_assert(Protocol::MaxTextureSlots == 8192); // shader opacity table offset

        explicit Scene(bool allowStableTop = true, std::future<void>* release = nullptr)
            : stableTopSupported(allowStableTop), releaseJob(release) {}

        ~Scene()
        {
            if (copyEvent)
            {
                if (copyFence && copyFenceValue && copyFence->GetCompletedValue() < copyFenceValue &&
                    SUCCEEDED(copyFence->SetEventOnCompletion(copyFenceValue, copyEvent)))
                    WaitForSingleObject(copyEvent, 2000);
                CloseHandle(copyEvent);
            }
            if (event)
            {
                if (fenceValue && fence->GetCompletedValue() < fenceValue && SUCCEEDED(fence->SetEventOnCompletion(fenceValue, event)))
                    WaitForSingleObject(event, 2000);
                CloseHandle(event);
            }
            if (texUploadRing && texUploadRingMapped)
            {
                texUploadRing->Unmap(0, nullptr);
                texUploadRingMapped = nullptr;
            }
        }

        // The adapter retains the packet through Execute and completion feedback.
        // GPU staging owns its copies after submission.
        void Update(Protocol::Packet& packet, ID3D12Device* adapter, ID3D12CommandQueue* direct, LogFunction log, bool warmingUp,
            ID3D12Fence* waitBefore = nullptr, uint64_t waitBeforeValue = 0, uint64_t resetHeadroom = 0)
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
                lastMotionFrame = shared->Frame.FrameIndex;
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
                    ResetSceneContents(log,resetHeadroom);
                sceneEpoch = shared->Frame.SceneEpoch;
                const auto buildStart = firstBuild ? GetTickCount64() : 0;
                LARGE_INTEGER begin{}, end{};
                if (firstBuild) log("DXR opacity maps: %s",hardwareOpacity ? "hardware + shader" : "shader");
                const auto oldWait=waitTicks, oldMeta=metaBytes, oldInstances=instanceBytes;
                const auto oldRebuild=rebuilt, oldUpdate=updated, oldSkip=skipped;
                QueryPerformanceCounter(&begin);
                traceWriter=(shared->Frame.Flags & Protocol::ReflectionFlags::Profile) ? log : nullptr;
                changedGroups={};
                const auto oldRefits = updatedPoses, oldReuses = reusedPoses;
                const auto built = Build(warmingUp);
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
                const bool profileScene = (shared->Frame.Flags & Protocol::ReflectionFlags::Profile) &&
                    (shared->Frame.Fx.Debug==21u || shared->Frame.Fx.Debug==22u);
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
                                key+"_processed_triangles="+std::to_string(g.triangles)+key+"_pages="+std::to_string(g.pages);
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
                maxBuildTicks = (std::max)(maxBuildTicks, elapsed);
                ++buildCount;
                ReportMemory(log);
                if (firstBuild)
                    log("DXR scene startup CPU: allocate scene resources %llu ms, prepare and submit first build %llu ms (%u new meshes, %u KiB geometry, %u KiB textures)",
                        buildStart - initStart, GetTickCount64() - buildStart, built, shared->GeometryBytes / 1024, shared->TextureBytes / 1024);
                shared->SeenSerial = shared->Serial;
                shared->Result = Protocol::Status::Ready;
                if (GetTickCount64() >= nextLog)
                {
                    nextLog = GetTickCount64() + 3000;
                    if (hardwareOpacity)
                        log("DXR uniform opacity maps: %zu resident meshes",size_t(std::count_if(bottoms.begin(),bottoms.end(),
                            [](const auto& pair){ return pair.second.opacitySlot!=0; })));
                    const auto smoothCount = std::count_if(residentMeta.begin(),residentMeta.begin()+placedInstances,
                        [](const auto& meta) { return (meta.motionAndNormals >> 1) != 0; });
                    log("DXR coverage serial %u: %u/%u placed, %u with vertex normals",
                        shared->Serial,placedInstances,shared->InstanceCount,uint32_t(smoothCount));
                    log("DXR scene: %u/%u placed instances (%u storefronts, %u emissive, %zu sign guides), %u resident meshes (%u new, %u rejected), %u textures (%.1f/%.1f MiB), %.1f/%u MiB of geometry (%.1f MiB storefronts), %u instances skipped by budget",
                        shared->BuiltInstances, shared->InstanceCount, placedStorefronts, placedEmissive, signs.size(), shared->ResidentMeshes, built, rejectedMeshes,
                        residentTextures, residentTextureBytes / 1048576.0, texturePoolBytes / 1048576.0,
                        residentBytes / 1048576.0, blasBudgetMiB, residentStorefrontBytes / 1048576.0, shared->SkippedByBudget);
                }
            }
            catch (const std::exception& failure)
            {
                residentMeta.clear();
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
        bool Unavailable() const
        {
            return shared && (shared->Result == Protocol::Status::Unsupported || shared->Result == Protocol::Status::Failed);
        }

        // For permanent removal after the host has drained both render
        // queues. The upload and detail queues belong to this scene.
        bool RetireAfterDrain(LogFunction log, uint64_t headroom)
        {
            if (!fence || fence->GetCompletedValue() != fenceValue) return false;
            WaitForCopyFence(copyFenceValue);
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
                residentBytes,residentTextureBytes,detail.tlas&1u,(detail.tlas>>1u)&1u,(detail.tlas>>2u)&1u,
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

        void MarkFailed()
        {
            shared->Result = Protocol::Status::Failed;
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
                return slot <= textureSizes.size() && textureSizes[slot-1] != 0;
            });
        }
        ID3D12Resource* BindlessTexture(uint32_t i) const { return i < Protocol::MaxBindlessTextures ? bindlessTextures[i].Get() : nullptr; }
        DXGI_FORMAT BindlessFormat(uint32_t i) const { return i < Protocol::MaxBindlessTextures ? bindlessFormats[i] : DXGI_FORMAT_R8G8B8A8_UNORM; }
        uint32_t BindlessVersion() const { return bindlessVersion; }
        uint32_t BindlessSlotVersion(uint32_t i) const { return i < Protocol::MaxBindlessTextures ? bindlessSlotVersions[i] : 0u; }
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
            for (const auto& inst : lastTransforms)
            {
                if (inst.ResidencyOnly()) continue;
                auto it = bottoms.find(inst.Id);
                if (it == bottoms.end()) continue;
                QueryBox box{};
                WorldBounds(it->second,inst.Transform,box);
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
            for (const auto& inst:lastTransforms)
            {
                if (inst.ResidencyOnly()) continue;
                QueryBox box{};
                if (auto b=bottoms.find(inst.Id);b!=bottoms.end()) WorldBounds(b->second,inst.Transform,box);
                else if (auto page=detail.pages.find(inst.Id);page!=detail.pages.end()) WorldBounds(page->second,inst.Transform,box);
                if (!box.valid) { volume.valid=false; return; }
                volume.Add(box.lo,box.hi);
            }
        }

        void StaticKeys(const float* origin, uint32_t (&keys)[256]) const
        {
            if (!gridCached || std::memcmp(gridXY,origin,sizeof(gridXY)))
            {
                std::memcpy(gridXY,origin,sizeof(gridXY));
                std::fill_n(geometryCells,256,0u);
                for (const auto& box : footprints)
                {
                    int lo[2], hi[2];
                    for (int a=0; a<2; ++a)
                    {
                        lo[a] = int(std::clamp(std::floor((box.lo[a]-origin[a]-12.f)/24.f),0.f,16.f));
                        hi[a] = int(std::clamp(std::floor((box.hi[a]-origin[a]+12.f)/24.f),-1.f,15.f));
                    }
                    for (int y=lo[1];y<=hi[1];++y)
                        for (int x=lo[0];x<=hi[0];++x)
                            geometryCells[y*16+x] += box.key;
                }
                gridCached = true;
            }
            std::memcpy(keys,geometryCells,sizeof(keys));
        }

        // Quantize world transforms independently of the camera grid. Addition
        // keeps the cell key stable when the adapter only reorders instances.
        void HashCasters(const float* origin, uint32_t (&keys)[256], Protocol::IrradianceGrid* local, bool trackBounds) const
        {
            for (const auto& inst : lastTransforms)
            {
                if (inst.ResidencyOnly()) continue;
                const float x = inst.Transform[0][3], y = inst.Transform[1][3];
                const float u = (x - origin[0]) / 24.f, v = (y - origin[1]) / 24.f;
                const bool nearby = u > -1 && v > -1 && u < 17 && v < 17;
                if (!nearby && !(local && trackBounds)) continue;
                auto quantized = [](float v)
                {
                    return std::bit_cast<uint32_t>(std::floor(v));
                };
                uint32_t hash = inst.Owner ^ uint32_t(inst.Id) ^ uint32_t(inst.Id>>32u);
                for (const auto& row : inst.Transform)
                {
                    hash = (hash ^ quantized(row[3]*4.f))*16777619u;
                    for (int k=0;k<3;++k) hash = (hash ^ quantized(row[k]*8.f+0.5f))*16777619u;
                }
                hash ^= hash>>16u;
                if (local && trackBounds)
                {
                    QueryBox box{};
                    uint32_t refit = 0;
                    if (auto b=bottoms.find(inst.Id);b!=bottoms.end())
                    {
                        WorldBounds(b->second,inst.Transform,box);
                        refit=b->second.refitFrame;
                    }
                    else if (auto page=detail.pages.find(inst.Id);page!=detail.pages.end())
                        WorldBounds(page->second,inst.Transform,box);
                    if (box.valid)
                        local->AddCaster(box.lo[0]-origin[0],box.lo[1]-origin[1],
                            box.hi[0]-origin[0],box.hi[1]-origin[1],hash,refit);
                    else local->AddCaster(x-origin[0],y-origin[1],x-origin[0],y-origin[1],hash,refit);
                }
                else if (local) local->Add(x-origin[0],y-origin[1],hash);
                if (!nearby) continue;
                for (int j = std::max(0, int(std::floor(v - 0.5f))); j <= std::min(15, int(v + 0.5f)); ++j)
                    for (int i = std::max(0, int(std::floor(u - 0.5f))); i <= std::min(15, int(u + 0.5f)); ++i)
                        keys[j * 16 + i] += hash;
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
        bool HasLodTransitions() const { return lodTransitions[0] || lodTransitions[1]; }
        bool HasStorefronts() const { return placedStorefronts != 0 && shared && shared->Result == Protocol::Status::Ready; }
        bool HasEmissive() const { return placedEmissive != 0 && shared && shared->Result == Protocol::Status::Ready; }
        ID3D12Resource* TexturePool() const { return texturePool.Get(); }
        uint32_t TexturePoolWords() const { return static_cast<uint32_t>((TextureTableBytes + texturePoolBytes) / 4); }
        uint32_t RasterDisabled() const { return shared->RasterDisabled; }
        void ConfirmScreenEffects(uint32_t gpuUs, uint32_t activeFlags) const
        {
            // Publish the exclusions before the serial so the host keeps its own
            // screen-space pass when the matching DXR effect could not run.
            namespace F = Protocol::ReflectionFlags;
            constexpr uint32_t effects = F::Reflections | F::AmbientOcclusion | F::DiffuseGI | F::SunShadows;
            shared->SkippedScreenEffects = shared->Frame.Flags & effects & ~activeFlags;
            shared->DxrGpuUs = gpuUs;
            std::atomic_ref(shared->ScreenSerial).store(shared->FrameSerial, std::memory_order_release);
        }
        void ConfirmLocalShadows() const { shared->LocalShadowSerial = shared->FrameSerial; }
        const Protocol::FrameData* Frame() const
        {
            return shared && shared->Signature == Protocol::Magic ? &shared->Frame : nullptr;
        }

    private:
        const bool stableTopSupported;
        std::future<void>* const releaseJob; // optional slot owned by the renderer

        struct QueryBox
        {
            float lo[3], hi[3];
            unsigned kind;
            bool valid;

            bool operator==(const QueryBox&) const = default;
        };
        static void WorldBounds(const auto& bottom, const float (&transform)[3][4], QueryBox& box)
        {
            float local[2][3];
            box.valid = bottom.LocalBounds(local);
            for (int a = 0; a < 3; ++a)
            {
                const auto& row = transform[a];
                float lo = row[3]-0.05f, hi = row[3]+0.05f;
                for (int k = 0; k < 3; ++k)
                {
                    float u = row[k]*local[0][k], v = row[k]*local[1][k];
                    lo += (std::min)(u,v);
                    hi += (std::max)(u,v);
                }
                box.lo[a] = lo;
                box.hi[a] = hi;
                box.valid &= std::isfinite(lo) && std::isfinite(hi);
            }
        }
        std::vector<QueryBox> queryBoxes[2]; // static tail and moving prefix
        mutable VisibilityGrid staticGrid{};
        struct Footprint { float lo[3], hi[3]; uint32_t key; };
        mutable DxrReflections::ReceiverVolume fixedReceivers{};
        std::vector<Footprint> footprints;
        bool canonicalDetail = false;
        struct GroupUpdates { uint32_t instances{},moving{},triangles{},pages{}; };
        std::array<GroupUpdates,5> changedGroups{};
        uint32_t staticReject = 0;
        // Only diffuse bindings participate in the static coverage map,
        // opacity micromaps and resident metadata's missing-texture fallback.
        std::bitset<Protocol::MaxTextureSlots> staticDiffuse;
        bool staticDiffuseChanged = false;
        mutable bool gridCached = false;
        mutable float gridXY[2]{};
        mutable uint32_t geometryCells[256]{};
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
        struct Bottom : PoseState
        {
            float bounds[2][3]{};
            ComPtr<ID3D12Resource> result;
            uint64_t bytes;
            uint32_t sourceFlags = 0, requestedAt = 0;
            uint64_t availableAfter = 0;
            bool flatDetail = false;
            unsigned detailLevel = 0;
            uint64_t pageKey = 0;
            float deviation = 0;
            uint32_t unusedSince = 0;
            uint32_t instanceMasks = 0; // conservative union for in-place BLAS updates
            std::vector<uint32_t> normals; // 1 octahedral uint32 per triangle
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
                std::memcpy(out, bounds, sizeof(bounds));
                if (!dynamic) return true;
                if (pose.empty() || pose.size() % 48) return false;
                // Trilinear dents and normalised skin weights are convex
                // combinations. Include bind positions for unweighted vertices.
                if (deform && pose.size() < 48 + 27*12) return false;
                for (size_t i = deform ? 48 : 0; i < (deform ? 48 + 27*12 : pose.size()); i += deform ? 12 : 48)
                {
                    float m[12]{};
                    std::memcpy(m, pose.data()+i, deform ? 12 : 48);
                    for (int a = 0; a < 3; ++a)
                    {
                        float lo = deform ? bounds[0][a]+m[a] : m[9+a];
                        float hi = deform ? bounds[1][a]+m[a] : m[9+a];
                        if (!deform)
                            for (int k = 0; k < 3; ++k)
                            {
                                const float u = m[3*k+a]*bounds[0][k], v = m[3*k+a]*bounds[1][k];
                                lo += (std::min)(u,v);
                                hi += (std::max)(u,v);
                            }
                        if (!std::isfinite(lo) || !std::isfinite(hi)) return false;
                        out[0][a] = (std::min)(out[0][a],lo);
                        out[1][a] = (std::max)(out[1][a],hi);
                    }
                }
                return true;
            }
            bool cutout = false;
            uint32_t opacitySlot = 0, opacityVersion = 0;
            bool emissive = false;
            bool storefront = false;
            uint32_t vertices = 0;
            uint32_t indices = 0;
            std::vector<EmitterTriangle> emitters;
            ComPtr<ID3D12Resource> vertexBuffer;
            D3D12_RESOURCE_STATES vertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> indexBuffer;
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
        EmissionControls emissionControls;
        struct MeshUpload
        {
            Protocol::Geometry mesh;
            const uint8_t* data;
            const uint8_t* palette = nullptr;
        };
#include "dxrdetail.inl"
        std::vector<MeshUpload> meshUploads;
        std::vector<Bottom*> updatedBottoms;
        std::array<uint32_t, Protocol::MaxTextureSlots> textureSizes{};
        struct Coverage { uint32_t words[4]{}, version=0; };
        std::vector<Coverage> coverage=std::vector<Coverage>(Protocol::MaxTextureSlots);
        bool hardwareOpacity=false;
        std::unordered_map<uint64_t,uint32_t> opacitySlots;
        uint32_t residentTextures = 0;
        uint64_t residentTextureBytes = 0;
        uint32_t texturePoolBytes = 0;
        bool atlasUploaded = false;
        std::vector<ComPtr<ID3D12Resource>> staging;
        struct RetiredResource
        {
            ComPtr<ID3D12Resource> resource;
            uint64_t readyFence = 0;
        };
        std::vector<RetiredResource> retired;

        void RetireResource(ComPtr<ID3D12Resource> res)
        {
            if (!res) return;
            // This submission follows the last direct frame (including its async
            // join), or waits for it on the compute queue. Its own fence survives
            // replacement of the host's shared fences during reconfiguration.
            retired.push_back({ std::move(res), fenceValue + 1 });
        }

        void ReclaimRetired()
        {
            if (retired.empty() || !fence) return;
            const uint64_t done = fence->GetCompletedValue();
            if (done == UINT64_MAX) return;
            std::erase_if(retired, [done](const RetiredResource& r) { return r.readyFence <= done; });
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
                else if (mask & 10u) panes += delta;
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
                if (!(d.InstanceMask & 14u)) continue;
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
                build.ScratchAccelerationStructureData = (shadow ? topScratch.Get() : subsetScratch.Get())->GetGPUVirtualAddress();
                list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
                Barrier(nullptr);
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

        struct TextureSlab
        {
            struct FreeRange
            {
                uint64_t offset = 0;
                uint64_t size = 0;
            };
            struct PendingFree
            {
                uint64_t offset = 0;
                uint64_t size = 0;
                uint64_t readyFence = 0;
            };
            ComPtr<ID3D12Heap> heap;
            uint64_t size = 0;
            uint64_t cursor = 0;
            uint32_t liveCount = 0;
            uint64_t retiredFence = 0;
            bool hadAllocations = false;
            std::vector<FreeRange> freeList;
            std::vector<PendingFree> pendingFrees;

            void ReclaimPending(uint64_t completedFence)
            {
                if (completedFence == UINT64_MAX) return;
                bool added = false;
                for (size_t i = 0; i < pendingFrees.size(); )
                {
                    if (completedFence >= pendingFrees[i].readyFence)
                    {
                        freeList.push_back({ pendingFrees[i].offset, pendingFrees[i].size });
                        pendingFrees[i] = pendingFrees.back();
                        pendingFrees.pop_back();
                        added = true;
                    }
                    else
                        ++i;
                }
                if (added && freeList.size() > 1)
                {
                    std::sort(freeList.begin(), freeList.end(),
                        [](const FreeRange& a, const FreeRange& b) { return a.offset < b.offset; });
                    size_t dst = 0;
                    for (size_t i = 1; i < freeList.size(); ++i)
                    {
                        if (freeList[dst].offset + freeList[dst].size >= freeList[i].offset)
                            freeList[dst].size = (std::max)(freeList[dst].size,
                                (freeList[i].offset + freeList[i].size) - freeList[dst].offset);
                        else
                            freeList[++dst] = freeList[i];
                    }
                    freeList.resize(dst + 1);
                }
                if (liveCount == 0 && pendingFrees.empty() && cursor > 0 && completedFence >= retiredFence)
                {
                    cursor = 0;
                    freeList.clear();
                    hadAllocations = true;
                }
            }
        };
        std::vector<TextureSlab> textureSlabs;
        ComPtr<ID3D12Resource> bindlessTextures[Protocol::MaxBindlessTextures];
        DXGI_FORMAT bindlessFormats[Protocol::MaxBindlessTextures]{};
        uint32_t bindlessSlotVersions[Protocol::MaxBindlessTextures]{};
        uint32_t bindlessSlabIndex[Protocol::MaxBindlessTextures]{};
        uint64_t bindlessSlabOffset[Protocol::MaxBindlessTextures]{};
        uint64_t bindlessSlabSize[Protocol::MaxBindlessTextures]{};
        bool bindlessSlabInit = false;
        uint32_t bindlessVersion = 0;

        bool CreateBindlessTexture(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& out,
            uint32_t& outSlab, uint64_t& outOffset, uint64_t& outSize, bool& outAliased)
        {
            if (!bindlessSlabInit)
            {
                std::fill(std::begin(bindlessSlabIndex), std::end(bindlessSlabIndex), UINT32_MAX);
                bindlessSlabInit = true;
            }
            outSlab = UINT32_MAX;
            outOffset = 0;
            outSize = 0;
            outAliased = false;
            // Use committed resources per texture: avoids placed-heap aliasing hazards on AMD RDNA3
            // while RetireBindlessTexture cleanly frees replaced textures via the 2-frame staging ring.
            D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
            const bool ok = SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out)));
            if (ok && out) out->SetName(L"DxrBindlessTex");
            return ok;
        }

        // Persistent 64 MiB (2 x 32 MiB) texture upload ring + dedicated DMA Copy Queue.
        static constexpr uint64_t TexRingHalfBytes = 32ull * 1024 * 1024;
        ComPtr<ID3D12Resource> texUploadRing;
        uint8_t* texUploadRingMapped = nullptr;
        ComPtr<ID3D12CommandQueue> copyQueue;
        ComPtr<ID3D12CommandAllocator> copyAllocators[2];
        ComPtr<ID3D12GraphicsCommandList> copyList;
        ComPtr<ID3D12Fence> copyFence;
        HANDLE copyEvent = nullptr;
        uint64_t copyFenceValue = 0;
        uint64_t copyDone[2]{};
        uint64_t pendingCopyWait = 0;
        bool asyncCopyInit = false;

        void EnsureTextureUploadInfra()
        {
            if (asyncCopyInit) return;
            asyncCopyInit = true;
            // Persistent 32 MiB upload ring buffer (eliminates per-texture CreateCommittedResource/Map/Unmap).
            try
            {
                auto ring = Buffer(TexRingHalfBytes * 3ull, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrTexRingUpload");
                D3D12_RANGE noRead{ 0, 0 };
                void* p = nullptr;
                if (SUCCEEDED(ring->Map(0, &noRead, &p)) && p)
                {
                    texUploadRing = std::move(ring);
                    texUploadRingMapped = static_cast<uint8_t*>(p);
                }
            }
            catch (...) {}

            // Dedicated DMA Copy Queue for overlapping texture uploads with graphics/DXR work.
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
            if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&copyQueue))) &&
                SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&copyAllocators[0]))) &&
                SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&copyAllocators[1]))) &&
                SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, copyAllocators[0].Get(), nullptr, IID_PPV_ARGS(&copyList))) &&
                SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyFence))))
            {
                copyList->Close();
                copyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            else
            {
                copyQueue.Reset();
                copyAllocators[0].Reset();
                copyAllocators[1].Reset();
                copyList.Reset();
                copyFence.Reset();
            }
        }

        void WaitForCopyFence(uint64_t target)
        {
            if (!copyFence || !target || copyFence->GetCompletedValue() >= target) return;
            if (copyEvent && SUCCEEDED(copyFence->SetEventOnCompletion(target, copyEvent)))
                WaitForSingleObject(copyEvent, INFINITE);
            else
                while (copyFence->GetCompletedValue() < target) SwitchToThread();
        }

        void RetireBindlessTexture(uint32_t bindlessIdx)
        {
            if (!bindlessTextures[bindlessIdx]) return;
            RetireResource(std::move(bindlessTextures[bindlessIdx]));
            const uint32_t oldSlab = bindlessSlabInit ? bindlessSlabIndex[bindlessIdx] : UINT32_MAX;
            if (oldSlab < textureSlabs.size() && textureSlabs[oldSlab].liveCount > 0)
            {
                auto& slab = textureSlabs[oldSlab];
                if (bindlessSlabSize[bindlessIdx] > 0)
                    slab.pendingFrees.push_back({ bindlessSlabOffset[bindlessIdx], bindlessSlabSize[bindlessIdx], fenceValue + 1ull });
                --slab.liveCount;
                if (slab.liveCount == 0)
                    slab.retiredFence = fenceValue + 1ull;
            }
            if (bindlessSlabInit)
            {
                bindlessSlabIndex[bindlessIdx] = UINT32_MAX;
                bindlessSlabOffset[bindlessIdx] = 0;
                bindlessSlabSize[bindlessIdx] = 0;
            }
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
        } spare[2];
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

        uint64_t metaBytes = 0, metaCopies = 0, instanceBytes = 0;
        uint32_t previousDynamicCount = 0;
        uint32_t previousStaticPins = 0;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> previousDescs;
        std::vector<uint64_t> previousMeshes;
        struct BuildTrace
        {
            uint32_t frame{},epoch{},serial{};
            LogFunction write{};
            // Retain the last submission per upload slot even without profiling.
            // A GPU error can surface several packets after the offending build.
            uint64_t signal{};
            uint32_t added{}, poses{}, placed{}, main{}, panes{}, emitters{}, shadows{}, gather{};
            const char* mainAction{};
        } buildTrace[3]{};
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
                const size_t base = packetIndex * 3;
                D3D12_RANGE read{ base * 8, (base + 3) * 8 };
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
        std::vector<uint32_t> slotOrder, pendingSlots;
        std::vector<uint8_t> assigned;
        std::vector<Protocol::Instance> staticPacket;
        uint64_t matchedSlots = 0, examinedSlots = 0;
        uint32_t staticReuses = 0, shiftedTails = 0, staticStorefronts = 0, staticEmissives = 0;

        void OrderRange(uint32_t begin, uint32_t end, uint32_t oldBegin, uint32_t oldEnd, bool fixed)
        {
            if (begin == end) return;
            auto key = [&](uint32_t i)
            {
                const auto& item = sceneInput[i];
                uint32_t location = 0;
                if (fixed)
                    for (auto& row : item.Transform)
                        location = location * 16777619u ^ std::bit_cast<uint32_t>(row[3]);
                return SlotKey{item.Id,item.Owner,location};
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
                slotOrder[pendingSlots[j]] = i;
                assigned[i] = 1;
                ++matchedSlots;
            }
            auto free = begin;
            for (auto slot : pendingSlots)
            {
                if (slotOrder[slot] != UINT32_MAX) continue;
                while (free < end && assigned[free]) ++free;
                if (free == end) throw std::runtime_error("invalid DXR instance permutation");
                slotOrder[slot] = free;
                slotKeys[slot] = key(free++);
            }
        }
        // Mirrors the single GPU metadata table, independent of upload packet rotation.
        std::vector<InstanceMeta> residentMeta;
        uint32_t lastMotionFrame = 0;

        static void Check(HRESULT hr, const char* message)
        {
            if (FAILED(hr))
                throw std::runtime_error(message);
        }

        ComPtr<ID3D12Resource> Buffer(UINT64 bytes, bool upload, D3D12_RESOURCE_STATES state, bool allowUav = true, const wchar_t* debugName = nullptr)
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
            result->SetName(name);
            return result;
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
            D3D12_QUERY_HEAP_DESC q{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 9, 0 };
            if (SUCCEEDED(queue->GetTimestampFrequency(&gpuHz)) && gpuHz &&
                SUCCEEDED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&buildQueries))))
            {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC d{};
                d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                d.Width = 9 * sizeof(uint64_t);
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
            metaBuffer = Buffer(Protocol::MaxInstances * sizeof(InstanceMeta), false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
            billboardBuffer = Buffer(Protocol::MaxBillboards * sizeof(Protocol::Billboard), false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
            blasBudgetMiB = std::clamp(shared->Frame.BlasBudgetMiB, Protocol::MinBlasBudgetMiB, Protocol::MaxBlasBudgetMiB);
            // All 8192 texture slots (both BC1/BC2/BC3 and uncompressed RGBA8) live in bindless Texture2D resources;
            // texturePool only stores headers, 8x8 opacity maps, and the procedural SurfaceAtlas (~1.5 MiB vs ~582 MiB).
            texturePoolBytes = 0;
#ifdef FF_DXR_OMM
            hardwareOpacity=SupportsOpacityMaps(device.Get());
#endif
            atlasUploaded = false;
            texturePool = Buffer(TextureTableBytes, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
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

        void UploadAtlas()
        {
            if (atlasUploaded) return;
            auto upload = Buffer(SurfaceAtlas::Bytes, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrAtlasUpload");
            // Generate in cached memory. The mip builder reads previous levels.
            std::vector<uint32_t> pixels(SurfaceAtlas::Bytes / 4);
            for (unsigned i = 0; i < SurfaceAtlas::Count; ++i)
                SurfaceAtlas::Generate(i, pixels.data() + i * SurfaceAtlas::SliceWords);
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0,0};
            Check(upload->Map(0, &noRead, &mapped), "could not map surface atlas");
            std::memcpy(mapped, pixels.data(), SurfaceAtlas::Bytes);
            upload->Unmap(0, nullptr);
            Transition(texturePool.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(texturePool.Get(), AtlasOffset, upload.Get(), 0, SurfaceAtlas::Bytes);
            Transition(texturePool.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            staging.push_back(std::move(upload));
            atlasUploaded = true;
        }

        // Each descriptor page lives until BeginPacket waits on the matching
        // allocator fence. A dispatch exposes only the preceding mip as an SRV.
        static constexpr UINT MipPageSize = 4096;
        std::vector<ComPtr<ID3D12DescriptorHeap>> mipPages[3];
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

        void GenerateMips(ID3D12Resource* tex, const D3D12_RESOURCE_DESC& desc, UINT flags, UINT& cursor)
        {
            const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            list->SetComputeRootSignature(mipRoot.Get());
            list->SetPipelineState(mipPipeline.Get());
            list->SetComputeRoot32BitConstant(1,flags & Protocol::TextureFlags::Srgb,0);
            for (UINT level=1;level<desc.MipLevels;++level,cursor+=2)
            {
                auto* heap = mipPages[packetIndex][cursor/MipPageSize].Get();
                if (level == 1 || cursor%MipPageSize == 0) list->SetDescriptorHeaps(1,&heap);
                auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
                auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
                cpu.ptr += (cursor%MipPageSize)*stride;
                gpu.ptr += (cursor%MipPageSize)*stride;
                D3D12_SHADER_RESOURCE_VIEW_DESC src{};
                src.Format = desc.Format;
                src.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                src.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                src.Texture2D.MostDetailedMip = level-1;
                src.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(tex,&src,cpu);
                cpu.ptr += stride;
                D3D12_UNORDERED_ACCESS_VIEW_DESC dst{};
                dst.Format = desc.Format;
                dst.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                dst.Texture2D.MipSlice = level;
                device->CreateUnorderedAccessView(tex,nullptr,&dst,cpu);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {tex,level,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                list->ResourceBarrier(1,&b);
                list->SetComputeRootDescriptorTable(0,gpu);
                list->Dispatch((std::max(1u,UINT(desc.Width)>>level)+7)/8,(std::max(1u,desc.Height>>level)+7)/8,1);
                std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
                list->ResourceBarrier(1,&b);
            }
        }

        void UploadTextures()
        {
            if (shared->TextureBytes == 0 || shared->TextureBytes > Protocol::TextureCapacity)
                return;

            EnsureTextureUploadInfra();
            const uint32_t ringSlot = packetIndex % 3u;
            uint64_t ringCursor = 0;
            UINT mipCursor = 0;
            // Upload directly on the scene Direct command list (using the persistent 64 MiB upload ring)
            // to avoid cross-queue SDMA/COPY-queue hangs on Windows AMD RDNA3 drivers.
            const bool useCopyQueue = false;
            ID3D12GraphicsCommandList* texCopyList = useCopyQueue ? copyList.Get() : list.Get();
            uint32_t asyncCopyCount = 0;
            auto allocTexUpload = [&](uint64_t bytes, ID3D12Resource*& outBuf, uint64_t& outOffset,
                uint8_t*& outPtr, ComPtr<ID3D12Resource>& fallbackOwner) -> bool
            {
                if (texUploadRing && texUploadRingMapped)
                {
                    const uint64_t aligned = (ringCursor + 511ull) & ~511ull;
                    if (aligned + bytes <= TexRingHalfBytes)
                    {
                        outBuf = texUploadRing.Get();
                        outOffset = uint64_t(ringSlot) * TexRingHalfBytes + aligned;
                        outPtr = texUploadRingMapped + outOffset;
                        ringCursor = aligned + bytes;
                        return true;
                    }
                }
                fallbackOwner = Buffer(bytes, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrTexFallbackUpload");
                const D3D12_RANGE noR{ 0, 0 };
                void* p = nullptr;
                if (FAILED(fallbackOwner->Map(0, &noR, &p)) || !p) return false;
                outBuf = fallbackOwner.Get();
                outOffset = 0;
                outPtr = static_cast<uint8_t*>(p);
                return true;
            };

            // One 8x8, two-bit opacity map per slot. Each cell covers the full
            // bilinear footprint, including wrap, so mixed cells always fall back.
            auto upload = Buffer(2 * TextureHeaderBytes, true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrTexHeaderUpload");
            void* mapped = nullptr;
            const D3D12_RANGE noRead{ 0, 0 };
            Check(upload->Map(0, &noRead, &mapped), "could not map texture upload");
            auto* dst = static_cast<uint8_t*>(mapped);
            // Pixel payloads go straight to their texture footprints. Only stage slot metadata here.

            size_t offset = 0;
            bool transitioned = false;
            while (shared->TextureBytes - offset >= sizeof(Protocol::TextureRecord))
            {
                Protocol::TextureRecord record{};
                std::memcpy(&record, shared->TextureData + offset, sizeof(record));
                const size_t pixelsOffset = offset + sizeof(record);
                if (!Protocol::ValidTexture(record,blasBudgetMiB)) break;
                const uint32_t index = record.Slot - 1;
                const auto tier = Protocol::TierForSlot(record.Slot);
                const uint32_t tierIndex = index - Protocol::TextureBase(tier);
                const uint32_t bcFormat = record.Flags & Protocol::TextureFlags::FormatMask;
                const uint64_t payloadBytes = Protocol::TexturePayloadBytes(record);
                if (payloadBytes > shared->TextureBytes - pixelsOffset)
                    break;
                staticDiffuseChanged |= staticDiffuse[index];
                constexpr uint32_t closeSlots = Protocol::TextureSlots(Protocol::DefaultBlasBudgetMiB, Protocol::TextureTier::Close);
                constexpr uint32_t detailedSlots = Protocol::TextureSlots(Protocol::DefaultBlasBudgetMiB, Protocol::TextureTier::Detailed);
                constexpr uint32_t standardSlots = Protocol::TextureSlots(Protocol::DefaultBlasBudgetMiB, Protocol::TextureTier::Standard);
                const uint32_t bindlessIdx = tier == Protocol::TextureTier::Close ? tierIndex :
                    tier == Protocol::TextureTier::Detailed ? (closeSlots + tierIndex) :
                    tier == Protocol::TextureTier::Standard ? (closeSlots + detailedSlots + tierIndex) :
                    tier == Protocol::TextureTier::Fallback ? (closeSlots + detailedSlots + standardSlots + tierIndex) : UINT32_MAX;
                if (bcFormat && bindlessIdx < Protocol::MaxBindlessTextures)
                {
                    const DXGI_FORMAT dxgiFmt = bcFormat == Protocol::TextureFlags::Bc1 ? DXGI_FORMAT_BC1_UNORM :
                        bcFormat == Protocol::TextureFlags::Bc2 ? DXGI_FORMAT_BC2_UNORM : DXGI_FORMAT_BC3_UNORM;
                    const uint32_t blockBytes = bcFormat == Protocol::TextureFlags::Bc1 ? 8u : 16u;
                    uint16_t mipCount = static_cast<uint16_t>((record.Flags & Protocol::TextureFlags::MipMask) >> Protocol::TextureFlags::MipShift);
                    if (!mipCount) mipCount = 1;
                    if (mipCount > 12) mipCount = 12;

                    D3D12_RESOURCE_DESC texDesc{};
                    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    texDesc.Width = record.Width;
                    texDesc.Height = record.Height;
                    texDesc.DepthOrArraySize = 1;
                    texDesc.MipLevels = mipCount;
                    texDesc.Format = dxgiFmt;
                    texDesc.SampleDesc.Count = 1;
                    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

                    ComPtr<ID3D12Resource> tex;
                    uint32_t newSlab = UINT32_MAX;
                    uint64_t newOffset = 0, newSize = 0;
                    bool texAliased = false;
                    if (CreateBindlessTexture(texDesc, tex, newSlab, newOffset, newSize, texAliased))
                    {
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[12]{};
                        UINT numRows[12]{};
                        UINT64 rowSizes[12]{};
                        UINT64 totalBytes = 0;
                        device->GetCopyableFootprints(&texDesc, 0, mipCount, 0, footprints, numRows, rowSizes, &totalBytes);
                        ID3D12Resource* texUploadRes = nullptr;
                        uint64_t texUploadOff = 0;
                        uint8_t* texMapped = nullptr;
                        ComPtr<ID3D12Resource> fallbackUpload;
                        if (allocTexUpload(totalBytes, texUploadRes, texUploadOff, texMapped, fallbackUpload))
                        {
                            const uint8_t* srcPtr = shared->TextureData + pixelsOffset;
                            uint32_t mw = record.Width, mh = record.Height;
                            for (UINT m = 0; m < mipCount; ++m)
                            {
                                const uint32_t srcPitch = ((mw + 3u) / 4u) * blockBytes;
                                const uint32_t rows = (mh + 3u) / 4u;
                                uint8_t* dstMip = texMapped + footprints[m].Offset;
                                for (uint32_t r = 0; r < rows; ++r)
                                    std::memcpy(dstMip + size_t(r) * footprints[m].Footprint.RowPitch, srcPtr + size_t(r) * srcPitch, srcPitch);
                                srcPtr += size_t(rows) * srcPitch;
                                mw = mw > 1u ? (mw >> 1u) : 1u;
                                mh = mh > 1u ? (mh >> 1u) : 1u;
                            }
                            if (fallbackUpload) fallbackUpload->Unmap(0, nullptr);
                            const bool useAsyncForThis = useCopyQueue && !texAliased;
                            if (texAliased)
                            {
                                D3D12_RESOURCE_BARRIER ab{};
                                ab.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                                ab.Aliasing.pResourceBefore = nullptr;
                                ab.Aliasing.pResourceAfter = tex.Get();
                                list->ResourceBarrier(1, &ab);
                            }
                            ID3D12GraphicsCommandList* dstCmd = useAsyncForThis ? texCopyList : list.Get();
                            for (UINT m = 0; m < mipCount; ++m)
                            {
                                D3D12_TEXTURE_COPY_LOCATION dstLoc{ tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                                dstLoc.SubresourceIndex = m;
                                D3D12_TEXTURE_COPY_LOCATION srcLoc{ texUploadRes, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                                srcLoc.PlacedFootprint = footprints[m];
                                srcLoc.PlacedFootprint.Offset += texUploadOff;
                                dstCmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                            }
                            if (useAsyncForThis) ++asyncCopyCount;
                            Transition(tex.Get(), useAsyncForThis ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                            if (fallbackUpload) staging.push_back(std::move(fallbackUpload));
                            RetireBindlessTexture(bindlessIdx);
                            bindlessTextures[bindlessIdx] = std::move(tex);
                            bindlessSlabIndex[bindlessIdx] = newSlab;
                            bindlessSlabOffset[bindlessIdx] = newOffset;
                            bindlessSlabSize[bindlessIdx] = newSize;
                            bindlessFormats[bindlessIdx] = dxgiFmt;
                            ++bindlessSlotVersions[bindlessIdx];
                            ++bindlessVersion;

                            if (!textureSizes[index]) ++residentTextures;
                            residentTextureBytes -= textureSizes[index];
                            residentTextureBytes += static_cast<uint32_t>(payloadBytes);
                            textureSizes[index] = static_cast<uint32_t>(payloadBytes);

                            uint32_t opacity[4]{};
                            const uint8_t* mip0 = shared->TextureData + pixelsOffset;
                            const uint32_t bw = (record.Width + 3u) / 4u;
                            const uint32_t bh = (record.Height + 3u) / 4u;
                            auto blockState = [&](uint32_t bx, uint32_t by) -> unsigned
                            {
                                const uint8_t* blk = mip0 + (size_t(by) * bw + bx) * blockBytes;
                                if (bcFormat == Protocol::TextureFlags::Bc1)
                                {
                                    const uint16_t c0 = uint16_t(blk[0]) | (uint16_t(blk[1]) << 8);
                                    const uint16_t c1 = uint16_t(blk[2]) | (uint16_t(blk[3]) << 8);
                                    if (c0 > c1) return 2u;
                                    uint32_t bits = uint32_t(blk[4]) | (uint32_t(blk[5]) << 8) |
                                        (uint32_t(blk[6]) << 16) | (uint32_t(blk[7]) << 24);
                                    unsigned st = 3u;
                                    for (int k = 0; k < 16 && st; ++k, bits >>= 2)
                                        st &= ((bits & 3u) == 3u) ? 1u : 2u;
                                    return st;
                                }
                                if (bcFormat == Protocol::TextureFlags::Bc2)
                                {
                                    uint64_t a = 0;
                                    std::memcpy(&a, blk, 8);
                                    if (a == 0ull) return 1u;
                                    if (a == ~0ull) return 2u;
                                    return 0u;
                                }
                                const uint8_t a0 = blk[0], a1 = blk[1];
                                uint64_t bits = 0;
                                std::memcpy(&bits, blk + 2, 6);
                                if (a0 == 255 && a1 == 255)
                                {
                                    for (int k = 0; k < 16; ++k, bits >>= 3)
                                        if ((bits & 7u) == 6u) return 0u;
                                    return 2u;
                                }
                                if (a0 == 0 && a1 == 0)
                                {
                                    for (int k = 0; k < 16; ++k, bits >>= 3)
                                        if ((bits & 7u) == 7u) return 0u;
                                    return 1u;
                                }
                                unsigned st = 3u;
                                for (int k = 0; k < 16 && st; ++k, bits >>= 3)
                                {
                                    const unsigned c = unsigned(bits & 7u);
                                    uint32_t alpha;
                                    if (c == 0u) alpha = a0;
                                    else if (c == 1u) alpha = a1;
                                    else if (a0 > a1) alpha = ((8u - c) * a0 + (c - 1u) * a1 + 3u) / 7u;
                                    else if (c == 6u) alpha = 0u;
                                    else if (c == 7u) alpha = 255u;
                                    else alpha = ((6u - c) * a0 + (c - 1u) * a1 + 2u) / 5u;
                                    st &= alpha == 0u ? 1u : alpha == 255u ? 2u : 0u;
                                }
                                return st;
                            };
                            for (unsigned y = 0; y < 8; ++y)
                                for (unsigned x = 0; x < 8; ++x)
                                {
                                    unsigned state = 3u;
                                    const int y0 = int(y * bh / 8) - 1;
                                    const int y1 = int(((y + 1) * bh + 7) / 8);
                                    const int x0 = int(x * bw / 8) - 1;
                                    const int x1 = int(((x + 1) * bw + 7) / 8);
                                    for (int j = y0; state && j <= y1; ++j)
                                        for (int i = x0; state && i <= x1; ++i)
                                        {
                                            const uint32_t u = uint32_t((i % int(bw) + int(bw)) % int(bw));
                                            const uint32_t v = uint32_t((j % int(bh) + int(bh)) % int(bh));
                                            state &= blockState(u, v);
                                        }
                                    opacity[y / 2] |= state << (2 * (x + 8 * (y & 1)));
                                }
                            std::memcpy(coverage[index].words, opacity, sizeof(opacity));
                            ++coverage[index].version;
                            const uint64_t mapOffset = uint64_t(index) * 16;
                            std::memcpy(dst + TextureHeaderBytes + mapOffset, opacity, sizeof(opacity));
                            const uint32_t header[4] = { 0u, record.Width, record.Height, record.Flags | (1u << 16u) | (bindlessIdx << 17u) };
                            std::memcpy(dst + mapOffset, header, sizeof(header));
                            if (!transitioned)
                            {
                                Transition(texturePool.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                                transitioned = true;
                            }
                            list->CopyBufferRegion(texturePool.Get(), TextureHeaderBytes + mapOffset, upload.Get(), TextureHeaderBytes + mapOffset, sizeof(opacity));
                            list->CopyBufferRegion(texturePool.Get(), uint64_t(index) * sizeof(header), upload.Get(), mapOffset, sizeof(header));
                        }
                    }
                    offset = pixelsOffset + static_cast<size_t>(payloadBytes);
                    continue;
                }
                const uint32_t pixelBytes = static_cast<uint32_t>(payloadBytes);
                if (bindlessIdx < Protocol::MaxBindlessTextures)
                {
                    D3D12_RESOURCE_DESC texDesc{};
                    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    texDesc.Width = record.Width;
                    texDesc.Height = record.Height;
                    texDesc.DepthOrArraySize = 1;
                    const UINT levels = std::bit_width(std::max(record.Width,record.Height));
                    texDesc.MipLevels = 1;
                    if (PrepareMips(mipCursor,levels))
                    {
                        texDesc.MipLevels = UINT16(levels);
                        texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    }
                    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    texDesc.SampleDesc.Count = 1;
                    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

                    ComPtr<ID3D12Resource> tex;
                    uint32_t newSlab = UINT32_MAX;
                    uint64_t newOffset = 0, newSize = 0;
                    bool texAliased = false;
                    if (!CreateBindlessTexture(texDesc,tex,newSlab,newOffset,newSize,texAliased) && texDesc.MipLevels > 1)
                    {
                        texDesc.MipLevels = 1;
                        texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                        CreateBindlessTexture(texDesc,tex,newSlab,newOffset,newSize,texAliased);
                    }
                    if (tex)
                    {
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
                        UINT numRows = 0;
                        UINT64 rowSize = 0, totalBytes = 0;
                        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);
                        ID3D12Resource* texUploadRes = nullptr;
                        uint64_t texUploadOff = 0;
                        uint8_t* texMapped = nullptr;
                        ComPtr<ID3D12Resource> fallbackUpload;
                        if (allocTexUpload(totalBytes, texUploadRes, texUploadOff, texMapped, fallbackUpload))
                        {
                            const auto* pixels = shared->TextureData + pixelsOffset;
                            const uint32_t srcPitch = record.Width * 4u;
                            auto* dstMip = texMapped + footprint.Offset;
                            for (uint32_t r = 0; r < record.Height; ++r)
                                std::memcpy(dstMip + size_t(r) * footprint.Footprint.RowPitch, pixels + size_t(r) * srcPitch, srcPitch);
                            if (fallbackUpload) fallbackUpload->Unmap(0, nullptr);

                            const bool useAsyncForThis = useCopyQueue && !texAliased && texDesc.MipLevels == 1;
                            if (texAliased)
                            {
                                D3D12_RESOURCE_BARRIER ab{};
                                ab.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                                ab.Aliasing.pResourceBefore = nullptr;
                                ab.Aliasing.pResourceAfter = tex.Get();
                                list->ResourceBarrier(1, &ab);
                            }
                            ID3D12GraphicsCommandList* dstCmd = useAsyncForThis ? texCopyList : list.Get();
                            D3D12_TEXTURE_COPY_LOCATION dstLoc{ tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                            dstLoc.SubresourceIndex = 0;
                            D3D12_TEXTURE_COPY_LOCATION srcLoc{ texUploadRes, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                            srcLoc.PlacedFootprint = footprint;
                            srcLoc.PlacedFootprint.Offset += texUploadOff;
                            dstCmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
                            if (useAsyncForThis) ++asyncCopyCount;
                            Transition(tex.Get(), useAsyncForThis ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                            if (texDesc.MipLevels > 1) GenerateMips(tex.Get(),texDesc,record.Flags,mipCursor);
                            if (fallbackUpload) staging.push_back(std::move(fallbackUpload));
                            RetireBindlessTexture(bindlessIdx);
                            bindlessTextures[bindlessIdx] = std::move(tex);
                            bindlessSlabIndex[bindlessIdx] = newSlab;
                            bindlessSlabOffset[bindlessIdx] = newOffset;
                            bindlessSlabSize[bindlessIdx] = newSize;
                            bindlessFormats[bindlessIdx] = DXGI_FORMAT_R8G8B8A8_UNORM;
                            ++bindlessSlotVersions[bindlessIdx];
                            ++bindlessVersion;

                            if (!textureSizes[index]) ++residentTextures;
                            residentTextureBytes -= textureSizes[index];
                            uint32_t bytes = pixelBytes;
                            for (UINT m=1;m<texDesc.MipLevels;++m)
                                bytes += 4u*std::max(1u,record.Width>>m)*std::max(1u,record.Height>>m);
                            residentTextureBytes += bytes;
                            textureSizes[index] = bytes;

                            uint32_t opacity[4]{};
                            for (unsigned y=0;y<8;++y)
                                for (unsigned x=0;x<8;++x)
                                {
                                    unsigned state=3;
                                    for (int j=int(y*record.Height/8)-1;state && j<=int(((y+1)*record.Height+7)/8);++j)
                                        for (int i=int(x*record.Width/8)-1;state && i<=int(((x+1)*record.Width+7)/8);++i)
                                        {
                                            const auto u=(i+int(record.Width))%int(record.Width);
                                            const auto v=(j+int(record.Height))%int(record.Height);
                                            const auto alpha=pixels[4*(v*record.Width+u)+3];
                                            state &= alpha==0 ? 1u : alpha==255 ? 2u : 0u;
                                        }
                                    opacity[y/2] |= state << (2*(x+8*(y&1)));
                                }
                            std::memcpy(coverage[index].words,opacity,sizeof(opacity));
                            ++coverage[index].version;
                            const uint64_t mapOffset = uint64_t(index)*16;
                            std::memcpy(dst+TextureHeaderBytes+mapOffset,opacity,sizeof(opacity));
                            const uint32_t header[4] = { 0u, record.Width, record.Height, record.Flags | (1u << 16u) | (bindlessIdx << 17u) };
                            std::memcpy(dst + mapOffset, header, sizeof(header));
                            if (!transitioned)
                            {
                                Transition(texturePool.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                                transitioned = true;
                            }
                            list->CopyBufferRegion(texturePool.Get(), TextureHeaderBytes+mapOffset,upload.Get(),
                                TextureHeaderBytes+mapOffset,sizeof(opacity));
                            list->CopyBufferRegion(texturePool.Get(), uint64_t(index) * sizeof(header), upload.Get(), mapOffset, sizeof(header));
                        }
                    }
                }
                offset = pixelsOffset + pixelBytes;
            }
            if (useCopyQueue)
            {
                copyList->Close();
                if (asyncCopyCount > 0)
                {
                    ID3D12CommandList* cLists[] = { copyList.Get() };
                    copyQueue->ExecuteCommandLists(1, cLists);
                    if (SUCCEEDED(copyQueue->Signal(copyFence.Get(), ++copyFenceValue)))
                    {
                        copyDone[ringSlot] = copyFenceValue;
                        pendingCopyWait = copyFenceValue;
                    }
                }
            }
            upload->Unmap(0, nullptr);
            if (transitioned)
            {
                Transition(texturePool.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                staging.push_back(std::move(upload));
            }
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
            ID3D12Resource *input, *output;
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
                    list->SetComputeRootShaderResourceView(0, job.input->GetGPUVirtualAddress());
                    list->SetComputeRootShaderResourceView(1, job.palette);
                    list->SetComputeRootUnorderedAccessView(2, job.output->GetGPUVirtualAddress());
                    const uint32_t counts[]{job.vertices,job.indices,job.bones,job.flags};
                    list->SetComputeRoot32BitConstants(3, 4, counts, 0);
                    list->Dispatch(((phase ? job.indices / 3 : job.vertices) + 63) / 64, 1, 1);
                }
            }
            barriers(2);
            return state;
        }

        static float halfValue(uint32_t bits)
        {
            const int exponent = (bits >> 10) & 31;
            const float m = float(bits & 1023) + (exponent ? 1024.0f : 0.0f);
            return std::ldexp((bits & 32768) ? -m : m, (exponent ? exponent : 1) - 25);
        }

#ifdef FF_DXR_OMM
        // Uniform OMM indices need no persistent OMM array. Bound the entire UV
        // triangle, including every touched cell, and leave all mixed triangles
        // to the shader. Unknown-opaque preserves the full alpha test.
        ComPtr<ID3D12Resource> UniformOpacity(const Protocol::Geometry& mesh,const uint8_t* data,uint32_t slot)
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
                    for (int axis=0;axis<2;++axis)
                    {
                        const auto bits=uv[ix]>>(axis*16);
                        if (!unitUV && (bits&0x7c00)==0x7c00) valid=false;
                        int v=int(std::floor((unitUV ? Protocol::UnitUVChannel(bits) : halfValue(bits))*8.f));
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
            auto upload=Buffer(count*4,true,D3D12_RESOURCE_STATE_GENERIC_READ,true,L"DxrOpacityUpload");
            void* ptr=nullptr;
            const D3D12_RANGE empty{0,0};
            Check(upload->Map(0,&empty,&ptr),"could not map opacity indices");
            std::memcpy(ptr,values.data(),count*4);
            upload->Unmap(0,nullptr);
            return upload;
        }
#endif

        bool BuildBottom(const MeshUpload& input, uint32_t& requiredBytes, bool detailPage = false)
        {
            const auto& mesh = input.mesh;
            const auto* data = input.data;
            constexpr UINT PositionSize = 3 * sizeof(float);
            const auto vertexBytes = uint64_t(mesh.Vertices) * PositionSize;
            const auto indexBytes = uint64_t(mesh.Indices) * sizeof(uint32_t);
            const bool hasUvs = (mesh.Flags & Protocol::GeometryFlags::HasUvs) != 0;
            const bool unitUV = (mesh.Flags & Protocol::GeometryFlags::UnitUV) != 0;
            const auto uvChannel = [unitUV](uint32_t bits) {
                return unitUV ? Protocol::UnitUVChannel(bits) : halfValue(bits);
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
            const bool emitCompact = measureCompact && !dynamic && !detailPage && !cutout &&
                !emissive && !storefront && frameCompactCount < MaxCompactsPerFrame;
            if (emitCompact) build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
            uint32_t opacitySlot=0;
            auto* inputs=&geometry.Triangles;
#ifdef FF_DXR_OMM
            auto triangles=geometry.Triangles;
            D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC linkage{};
            if (hardwareOpacity && cutout && !dynamic && !emissive && !storefront && hasUvs)
                if (const auto it=opacitySlots.find(mesh.Id);it!=opacitySlots.end())
                    if (auto indices=UniformOpacity(mesh,data,it->second))
                    {
                        opacitySlot=it->second;
                        inputs=&triangles;
                        linkage.OpacityMicromapIndexFormat=DXGI_FORMAT_R32_UINT;
                        linkage.OpacityMicromapIndexBuffer={indices->GetGPUVirtualAddress(),4};
                        staging.push_back(std::move(indices));
                        geometry.Type=D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
                        geometry.OmmTriangles={&triangles,&linkage};
                        build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DISABLE_OMMS;
                    }
#endif
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &sizes);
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
            const auto bytes = allocationBytes(sizes.ResultDataMaxSizeInBytes) +
                (dynamic ? allocationBytes(posedBytes) + allocationBytes(bindBytes) :
                 (shared->Frame.SceneEpoch & Protocol::RasterEpoch) ? vertexBytes + indexBytes : 0u);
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
            std::vector<uint32_t> normals(triCount);
            // Bound sampling metadata independently of the BLAS size. The full
            // mesh remains visible to all rays, including the cosine estimator.
            std::vector<EmitterTriangle> guides;
            float guideAreas[16]{};
            // Four direct-mapped opaque face candidates per rigid mesh.
            // Keep the original three positions, without normal or UV quantisation.
            float blockers[4][9]{}, areas[4]{};
            bool hasBlockers = false;
            const bool tangents = hasUvs && !dynamic && (mesh.Flags & Protocol::GeometryFlags::Tangents);
            const uint32_t tangentBase = triCount * (hasColors ? 6u : 3u);
            const uint32_t smoothBase = tangentBase + (tangents ? triCount * 2u : 0u);
            const auto* smooth = !dynamic && (mesh.Flags & Protocol::GeometryFlags::HasNormals) ?
                reinterpret_cast<const uint32_t*>(data + vertexBytes + indexBytes +
                    uint64_t(mesh.Vertices)*4*(int(hasUvs)+int(hasColors))) : nullptr;
            // Density is indexed backwards from UV0. Keep all other stream offsets relative to UV0.
            std::vector<uint32_t> attributes(triCount + smoothBase + (smooth ? triCount * 3u : 0u), 0u);
            auto* uvs = attributes.data() + triCount;
            for (uint32_t t = 0; t < triCount; ++t)
            {
                const uint32_t i0 = idx[t * 3 + 0];
                const uint32_t i1 = idx[t * 3 + 1];
                const uint32_t i2 = idx[t * 3 + 2];
                if (i0 < mesh.Vertices && i1 < mesh.Vertices && i2 < mesh.Vertices)
                {
                    const float* p0 = verts + i0 * 3;
                    const float* p1 = verts + i1 * 3;
                    const float* p2 = verts + i2 * 3;
                    const float ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
                    const float vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
                    normals[t] = Protocol::PackOctNormal(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx);
                    if (!dynamic && !cutout && !emissive && !storefront)
                    {
                        const float x = uy*vz-uz*vy, y = uz*vx-ux*vz, z = ux*vy-uy*vx;
                        const float area2 = x*x+y*y+z*z;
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
                        const EmitterTriangle tri{ {p0[0],p0[1],p0[2]}, {ux,uy,uz}, {vx,vy,vz} };
                        const float area = tri.Area();
                        const auto smallest = std::min_element(std::begin(guideAreas), std::end(guideAreas));
                        if (std::isfinite(area) && area > *smallest)
                        {
                            const auto at = size_t(smallest - guideAreas);
                            if (at == guides.size()) guides.push_back(tri);
                            else guides[at] = tri;
                            *smallest = area;
                        }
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
                    if (vertColors)
                    {
                        const auto c = (triCount + t) * 3u;
                        uvs[c] = vertColors[i0];
                        uvs[c + 1] = vertColors[i1];
                        uvs[c + 2] = vertColors[i2];
                    }
                    if (vertUvs)
                    {
                        const float du = uvChannel(vertUvs[i1]) - uvChannel(vertUvs[i0]);
                        const float dv = uvChannel(vertUvs[i1] >> 16) - uvChannel(vertUvs[i0] >> 16);
                        const float eu = uvChannel(vertUvs[i2]) - uvChannel(vertUvs[i0]);
                        const float ev = uvChannel(vertUvs[i2] >> 16) - uvChannel(vertUvs[i0] >> 16);
                        const float nx = uy*vz-uz*vy, ny = uz*vx-ux*vz, nz = ux*vy-uy*vx;
                        const float area = std::sqrt(nx*nx + ny*ny + nz*nz);
                        if (area > 1e-10f)
                        {
                            const float scale = std::sqrt(std::abs(du*ev-dv*eu)/area);
                            if (std::isfinite(scale)) std::memcpy(&attributes[triCount-1-t], &scale, sizeof(scale));
                        }
                        if (!tangents) continue;
                        const float sign = du * ev < dv * eu ? -1.0f : 1.0f;
                        uvs[tangentBase + t * 2] = Protocol::PackOctNormal(sign*(ux*ev-vx*dv), sign*(uy*ev-vy*dv), sign*(uz*ev-vz*dv));
                        uvs[tangentBase + t * 2 + 1] = Protocol::PackOctNormal(sign*(vx*du-ux*eu), sign*(vy*du-uy*eu), sign*(vz*du-uz*eu));
                    }
                }
                else
                {
                    normals[t] = 0x7fff7fffu;
                }
            }

            const uint8_t* palette = nullptr;
            const uint8_t* bindWeights = nullptr;
            const UINT64 paletteOffset = (bindBytes + 15) & ~UINT64(15);
            auto upload = Buffer(dynamic ? paletteOffset + mesh.Reserved * 48 : vertexBytes + indexBytes,
                true, D3D12_RESOURCE_STATE_GENERIC_READ, true, L"DxrBlasUpload");
            void* mapped = nullptr;
            const D3D12_RANGE noRead{ 0, 0 };
            Check(upload->Map(0, &noRead, &mapped), "could not map geometry upload");
            auto dst = static_cast<uint8_t*>(mapped);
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
            upload->Unmap(0, nullptr);
            ComPtr<ID3D12Resource> persistentVb, persistentIb;
            auto vertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (dynamic)
            {
                persistentVb = Buffer(posedBytes, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (persistentVb) persistentVb->SetName(L"DxrDynVb");
                persistentIb = Buffer(bindBytes, false, D3D12_RESOURCE_STATE_COPY_DEST, false);
                if (persistentIb) persistentIb->SetName(L"DxrDynBindIb");
                list->CopyBufferRegion(persistentIb.Get(), 0, upload.Get(), 0, bindBytes);
                Transition(persistentIb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                const SkinDispatch bind{persistentIb.Get(),persistentVb.Get(),upload->GetGPUVirtualAddress()+paletteOffset,
                    mesh.Vertices,mesh.Indices,(mesh.Flags & Protocol::GeometryFlags::Deform) ? 0u : mesh.Reserved,poseFlags,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                vertexState = SkinBatch(&bind,1);
                inputs->VertexBuffer.StartAddress = persistentVb->GetGPUVirtualAddress();
                inputs->IndexBuffer = persistentIb->GetGPUVirtualAddress();
            }
            else
            {
                inputs->VertexBuffer.StartAddress = upload->GetGPUVirtualAddress();
                inputs->IndexBuffer = upload->GetGPUVirtualAddress() + vertexBytes;
            }

            const uint64_t scratchCapacity = bottomScratch ? bottomScratch->GetDesc().Width : 0;
            ComPtr<ID3D12Resource> pageScratch;
            if (detailPage)
                pageScratch = Buffer(sizes.ScratchDataSizeInBytes,false,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            else if (sizes.ScratchDataSizeInBytes > scratchCapacity)
            {
                if (bottomScratch)
                    staging.push_back(std::move(bottomScratch));
                bottomScratch = Buffer((std::max)(sizes.ScratchDataSizeInBytes, (std::max)(scratchCapacity * 2, uint64_t(8ull << 20))),
                    false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            auto result = Buffer(sizes.ResultDataMaxSizeInBytes, false, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
            if (result) result->SetName(dynamic ? L"DxrBlasDynamic" : L"DxrBlasStatic");
            build.DestAccelerationStructureData = result->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = (detailPage ? pageScratch.Get() : bottomScratch.Get())->GetGPUVirtualAddress();
            if (detailPage)
            {
                detail.batch.list->BuildRaytracingAccelerationStructure(&build,0,nullptr);
                detail.batch.retained.push_back(std::move(pageScratch));
                detail.batch.retained.push_back(std::move(upload));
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
            if (!detailPage)
            {
                Barrier(bottomScratch.Get());
                staging.push_back(std::move(upload));
            }
            Bottom entry{};
            entry.sourceFlags = mesh.Flags;
            entry.result = std::move(result);
            entry.bytes = bytes;
            entry.normals = std::move(normals);
            entry.emitters = std::move(guides);
            if (hasBlockers)
            {
                const auto first = attributes.size();
                entry.blockerOffset = static_cast<uint32_t>(first-triCount);
                attributes.resize(first + sizeof(blockers)/sizeof(uint32_t));
                std::memcpy(attributes.data()+first,blockers,sizeof(blockers));
            }
            if (!dynamic && (shared->Frame.SceneEpoch & Protocol::RasterEpoch))
            {
                const auto first = attributes.size();
                entry.rasterOffset = uint32_t(entry.normals.size() + first);
                attributes.resize(first + (vertexBytes + indexBytes) / 4);
                std::memcpy(attributes.data()+first,data,vertexBytes+indexBytes);
            }
            if (poseFlags & Bottom::PoseDelta)
            {
                // Index the per-vertex motion stream backwards from this static
                // table. Repacking then needs no fixups or per-refit index copy.
                entry.poseIndices = uint32_t(attributes.size());
                attributes.reserve(attributes.size()+mesh.Indices);
                for (uint32_t k = 0; k < mesh.Indices; ++k)
                {
                    uint32_t vertex = idx[k] < mesh.Vertices ? idx[k] : 0u;
                    attributes.push_back(entry.poseIndices + 2u*(mesh.Vertices-vertex));
                }
            }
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
            entry.vertexBuffer = std::move(persistentVb);
            entry.vertexState = vertexState;
            entry.indexBuffer = std::move(persistentIb);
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

        void UpdateBottom(Bottom& bottom, uint64_t& dynScratchCursor)
        {
            constexpr UINT PositionSize = 3 * sizeof(float);
            bottom.refitFrame = shared->Frame.FrameIndex;
            D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
            geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags = bottom.emissive ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION :
                bottom.cutout ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.VertexCount = bottom.vertices;
            geometry.Triangles.VertexBuffer.StartAddress = bottom.vertexBuffer->GetGPUVirtualAddress();
            geometry.Triangles.VertexBuffer.StrideInBytes = PositionSize;
            geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            geometry.Triangles.IndexCount = bottom.indices;
            geometry.Triangles.IndexBuffer = bottom.indexBuffer->GetGPUVirtualAddress();

            const uint64_t scratchOffset = (dynScratchCursor + 255) & ~uint64_t(255);
            dynScratchCursor = scratchOffset + bottom.updateScratchBytes;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
            build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            build.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            build.Inputs.NumDescs = 1;
            build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            build.Inputs.pGeometryDescs = &geometry;
            build.SourceAccelerationStructureData = bottom.result->GetGPUVirtualAddress();
            build.DestAccelerationStructureData = bottom.result->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = dynamicScratch->GetGPUVirtualAddress() + scratchOffset;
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
                Check(fence->SetEventOnCompletion(value, event), "could not wait for scene build");
                const DWORD wait = WaitForSingleObject(event, 1000);
                // Removal also signals the event. Never recycle this packet or
                // read its query results when the fence reports device loss.
                completed = fence->GetCompletedValue();
                if (completed == UINT64_MAX)
                    throw std::runtime_error("device removed while waiting for scene build");
                lastObservedCompletion = completed;
                if (wait != WAIT_OBJECT_0 || completed < value)
                    throw std::runtime_error("scene build timed out");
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
        uint64_t buildTicks = 0, maxBuildTicks = 0;
        uint32_t buildCount = 0;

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
        void UploadAttributes(std::vector<Bottom*>& added, const std::vector<Bottom*>& updated)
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
            const AttributePlan plan(normalCapacityBytes,previousWords,normalWords,freeWords);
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
                constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                auto next = Buffer(plan.capacity,false,readable,false,L"DxrNormalBuffer");
                if (plan.copyBytes)
                {
                    Transition(normalBuffer.Get(),readable,D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Transition(next.Get(),readable,D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyBufferRegion(next.Get(),0,normalBuffer.Get(),0,plan.copyBytes);
                    // Finish the prefix copy before overlapping patches to
                    // reused holes and this packet's animated normals.
                    Transition(next.Get(),D3D12_RESOURCE_STATE_COPY_DEST,readable);
                    migratedBytes += plan.copyBytes;
                    ++attributeGrows;
                }
                RetireResource(std::move(normalBuffer));
                normalBuffer = std::move(next);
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
            Transition(normalBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            uint64_t cursor = 0;
            auto write = [&](const Bottom& mesh, bool full)
            {
                const auto normalBytes = mesh.NormalWords() * 4ull;
                const auto uvBytes = full ? mesh.uvs.size() * 4 : 0;
                const UINT64 offset = mesh.triangleOffset * 4ull;
                if (mesh.dynamic)
                {
                    auto* vb = mesh.vertexBuffer.Get();
                    const bool readable = (mesh.vertexState & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
                    if (!readable) Transition(vb, mesh.vertexState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    list->CopyBufferRegion(normalBuffer.Get(), offset, vb, UINT64(mesh.vertices) * 12, normalBytes);
                    if (!readable) Transition(vb, D3D12_RESOURCE_STATE_COPY_SOURCE, mesh.vertexState);
                    else skippedTransitions += 2;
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
                list->CopyBufferRegion(normalBuffer.Get(), offset + (mesh.dynamic ? normalBytes : 0),
                    normalPatchUpload.Get(), cursor, upload);
                cursor += upload;
            };
            for (auto* mesh : added) write(*mesh, true);
            if (!repack)
                for (auto* mesh : updated) write(*mesh, false);
            if (mapped) normalPatchUpload->Unmap(0, nullptr);
            if (normalPatchCapacity > (8u << 20))
            {
                staging.push_back(std::move(normalPatchUpload));
                normalPatchCapacity = 0;
            }
            Transition(normalBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            LARGE_INTEGER end{};
            QueryPerformanceCounter(&end);
            const auto elapsed = uint64_t(end.QuadPart - begin.QuadPart);
            maxAttributeTicks = (std::max)(maxAttributeTicks,elapsed);
            if (grow || repack) maxResizeTicks = (std::max)(maxResizeTicks,elapsed);
        }

        void ReportMemory(LogFunction log)
        {
            auto bytes = [](const ComPtr<ID3D12Resource>& r) -> uint64_t
            {
                return r ? (r->GetDesc().Width + 65535) & ~uint64_t(65535) : 0;
            };
            const auto scratch = bytes(topScratch) + bytes(subsetScratch) + bytes(bottomScratch) + bytes(dynamicScratch);
            const auto tables = bytes(top) + bytes(metaBuffer) + bytes(subsets[0]) + bytes(subsets[1]) + bytes(shadowTop) + bytes(compactInstances);
            auto uploads = bytes(normalPatchUpload) + bytes(dynamicUpload) + bytes(instances) + bytes(metaUpload);
            uint64_t transient = 0;
            for (const auto& r : staging) transient += bytes(r);
            for (const auto& p : spare)
            {
                uploads += bytes(p.instances) + bytes(p.metaUpload) + bytes(p.dynamicUpload) + bytes(p.normalPatchUpload);
                for (const auto& r : p.staging) transient += bytes(r);
            }
            const auto texMem = bytes(texturePool) + residentTextureBytes;
            const auto total = residentBytes + texMem + normalCapacityBytes + scratch + tables + uploads + transient;
            peakBytes = (std::max)(peakBytes, total);
            const auto now = GetTickCount64();
            if (!sampleStart) sampleStart = now;
            if (now < nextLog) return;
            constexpr double mib = 1048576.0;
            const double seconds = double(now - sampleStart) * 0.001;
            log("DXR scene buffers MiB (estimated, includes uploads): %.1f peak %.1f, BLAS %.1f textures %.1f attributes %.1f TLAS/meta %.1f scratch %.1f uploads %.1f transient %.1f, attribute copies %.1f MiB, repacks %u, evictions %.1f/s",
                total/mib, peakBytes/mib, residentBytes/mib, texMem/mib, normalCapacityBytes/mib, tables/mib,
                scratch/mib, uploads/mib, transient/mib, attributeUploads/mib, repacks, seconds > 0 ? evictions/seconds : 0.0);
            LARGE_INTEGER hz{};
            if (QueryPerformanceFrequency(&hz) && buildCount)
                log("DXR scene CPU (including previous build fence): %u builds, avg %.3f ms, max %.3f ms",
                    buildCount, 1000.0 * buildTicks / hz.QuadPart / buildCount, 1000.0 * maxBuildTicks / hz.QuadPart);
            if (buildCount && hz.QuadPart)
                log("DXR scene allocator wait %.3f ms/build, TLAS %u rebuilds, %u updates, %u unchanged",
                    1000.0 * waitTicks / hz.QuadPart / buildCount, rebuilt, updated, skipped);
            if (maxAttributeTicks && hz.QuadPart)
                log("DXR attributes: %u GPU migrations, %.1f MiB copied, CPU max %.3f ms, resize or repack max %.3f ms",
                    attributeGrows,migratedBytes/mib,1000.0*maxAttributeTicks/hz.QuadPart,1000.0*maxResizeTicks/hz.QuadPart);
            maxAttributeTicks = maxResizeTicks = migratedBytes = attributeGrows = 0;
            log("DXR specialised TLAS instances: panes %u, emitters %u, shadows %u (0 uses scene), GPU gather %u", subsetCounts[0], subsetCounts[1], shadowCount, unsigned(gpuLists));
            if (buildCount)
                log("DXR scene upload per build: metadata %.1f KiB in %.1f spans, instances %.1f KiB",
                    double(metaBytes)/1024/buildCount, double(metaCopies)/buildCount, double(instanceBytes)/1024/buildCount);
            log("DXR subset reuse: %u prefix packets, %u TLAS builds avoided, main instances %u/%u",
                reusedIndices, reusedStructures, worldCount ? worldCount : placedInstances, placedInstances);
            log("DXR TLAS work: %u compact world updates avoided, %u GPU gathers avoided, %u shadow refits",
                skippedWorld, skippedGathers, shadowUpdates);
            reusedIndices = reusedStructures = skippedWorld = skippedGathers = shadowUpdates = 0;
            log("DXR scene slots: %llu/%llu retained, %u full packets reused static tail",
                matchedSlots, examinedSlots, staticReuses);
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
            metaBytes = metaCopies = instanceBytes = 0;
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
            sampleStart = now;
            attributeUploads = repacks = evictions = 0;
        }

        // Only detached ownership crosses threads. Destroy placed resources
        // and any references still in retirement lists before their heaps.
        struct DrainedScene
        {
            decltype(textureSlabs) heaps;
            decltype(bindlessTextures) textures;
            decltype(retired) resources;
            decltype(staging) uploads;
            decltype(bottoms) meshes;
        };

        bool DeferDrainedScene(LogFunction log, uint64_t headroom)
        {
            if (!releaseJob) return false;
            const bool busy = releaseJob->valid() &&
                releaseJob->wait_for(std::chrono::seconds(0)) != std::future_status::ready;
            const auto bytes = residentBytes + residentTextureBytes + normalCapacityBytes;
            if (!CanDeferSceneRelease(headroom,bytes,busy)) return false;
            try
            {
                auto old = std::make_unique<DrainedScene>();
                old->meshes.swap(bottoms);
                old->uploads.swap(staging);
                old->resources.swap(retired);
                old->heaps.swap(textureSlabs);
                for (uint32_t i = 0; i < Protocol::MaxBindlessTextures; ++i)
                    old->textures[i].Swap(bindlessTextures[i]);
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
            WaitForCopyFence(copyFenceValue);
            const auto drained = GetTickCount64();
            pendingCopyWait = 0;
            for (auto& p : spare) p = {};
            singlePacket = false;
            packetIndex = nextPacket = 0;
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
            staticPacket.clear();
            previousDynamicCount = 0;
            previousStaticPins = 0;
            staticGridValid = false;
            signs.clear();
            emitterInputs.clear();
            emitters.clear();
            ++emitterRevision;
            drift = 0;
            log("DXR scene: discarding %zu meshes (%.1f MiB geometry) and %u texture slots from the previous scene",
                bottoms.size(), residentBytes / 1048576.0, residentTextures);
            const auto detailStart = GetTickCount64();
            ResetDetail();
            const auto detailDone = GetTickCount64();
            // Scene, copy and detail queues are drained. Keep descriptor
            // invalidation and all epoch bookkeeping on the submission thread.
            const bool deferred = DeferDrainedScene(log,headroom);
            bottoms.clear();
            opacitySlots.clear();
            staging.clear();
            retired.clear();
            const auto geometryDone = GetTickCount64();
            for (uint32_t bi = 0; bi < Protocol::MaxBindlessTextures; ++bi)
            {
                bindlessTextures[bi].Reset();
                bindlessFormats[bi] = DXGI_FORMAT_UNKNOWN;
                bindlessSlabIndex[bi] = UINT32_MAX;
                bindlessSlabOffset[bi] = 0;
                bindlessSlabSize[bi] = 0;
                ++bindlessSlotVersions[bi];
            }
            textureSlabs.clear();
            const auto texturesDone = GetTickCount64();
            frameCompactCount = 0;
            ++bindlessVersion;
            residentBytes = residentStorefrontBytes = 0;
            placedInstances = placedStorefronts = placedEmissive = 0;
            tlasPoolSize = 0;
            subsetCounts[0] = subsetCounts[1] = shadowCount = worldCount = shadowRefits = 0;
            gpuLists = false;
            textureSizes.fill(0);
            residentTextures = 0;
            residentTextureBytes = 0;
            normalBuffer.Reset();
            holes.clear();
            normalWords = 0;
            normalCapacityBytes = 0;
            bottomScratch.Reset();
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
            log("DXR scene reset %llu ms (fences %llu, packets %llu, detail %llu, geometry %llu, textures %llu, other %llu, deferred %u)",
                done-start,drained-start,detailStart-drained,detailDone-detailStart,geometryDone-detailDone,
                texturesDone-geometryDone,done-texturesDone,unsigned(deferred));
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

        uint32_t Build(bool warmingUp)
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
            if (!sparse) BeginPacket();
            // Read only CPU mirrors until the upload packet is actually needed.
            // Decode once, before the allocator wait. Packet storage stays valid
            // until the host receives the acknowledgement for this build.
            poses.Begin();
            meshUploads.clear();
            updatedBottoms.clear();
            {
                size_t scan = 0;
                while (scan < shared->GeometryBytes)
                {
                    Protocol::Geometry mesh;
                    if (shared->GeometryBytes - scan < sizeof(mesh))
                        throw std::runtime_error("truncated scene mesh header");
                    std::memcpy(&mesh, shared->GeometryData + scan, sizeof(mesh));
                    const bool isVertexUpdate = (mesh.Flags & Protocol::GeometryFlags::VertexUpdate) != 0;
                    const uint64_t bytes = sizeof(mesh) + Protocol::GeometryPayload(mesh);
                    const bool dynamic = (mesh.Flags & Protocol::GeometryFlags::Dynamic) != 0;
                    if ((isVertexUpdate && (mesh.Flags & Protocol::GeometryFlags::HasNormals)) ||
                        ((mesh.Flags & Protocol::GeometryFlags::Deform) && mesh.Reserved != 8) ||
                        (dynamic ? (!mesh.Reserved || mesh.Reserved > 192) : (isVertexUpdate || mesh.Reserved)) ||
                        !mesh.Vertices || (!isVertexUpdate && (!mesh.Indices || mesh.Indices % 3)) || bytes > shared->GeometryBytes - scan)
                        throw std::runtime_error("invalid scene mesh counts");
                    const auto* payload = shared->GeometryData + scan + sizeof(mesh);
                    if (!isVertexUpdate)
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
                    scan += bytes;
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
            poses.Prepare(options.weightedPoses,
                [&](uint64_t id) { return !scanInstances || inUse(id); },
                !(disabled & Protocol::PerfDisable::PoseCopies));
            const auto totalDynUploadBytes = poses.uploadBytes;
            const auto totalDynScratchBytes = poses.scratchBytes;
            reusedPoses += poses.unchanged;
            unweightedChanges += poses.unweighted;
            mergedPoses += poses.replaced;
            if (poses.jobs.empty() && (poses.unchanged || poses.unweighted)) ++skippedPoseMaps;
            // Overlap packet validation and membership lookup with the previous
            // GPU submission. Wait before touching staging or command allocators.
            if (sparse) BeginPacket();
            ReclaimRetired();
            if (scanInstances)
            {
                const size_t beforeEvict = bottoms.size();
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
                    RetireResource(std::move(bottom.result));
                    if (bottom.dynamic)
                    {
                        RetireResource(std::move(bottom.vertexBuffer));
                        RetireResource(std::move(bottom.indexBuffer));
                    }
                    FreeWords(bottom.triangleOffset, bottom.Words());
                    ++evictions;
                    ForgetDetailAsset(it->first);
                    it = bottoms.erase(it);
                }
                evicted = bottoms.size() != beforeEvict;
            }
            evicted |= TrimDetail();
            Check(allocator->Reset(), "could not reset scene allocator");
            Check(list->Reset(allocator.Get(), nullptr), "could not reset scene list");
            frameCompactCount = 0;

            const UINT queryBase = packetIndex * 3;
            if (buildQueries) list->EndQuery(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
            Barrier(nullptr);
            UploadAtlas();
            staticDiffuseChanged = false;
            UploadTextures();
            opacitySlots.clear();
            if (hardwareOpacity && hasNewMeshes)
                for (uint32_t i=shared->DynamicCount;i<shared->InstanceCount;++i)
                {
                    const auto& inst=shared->Instances[i];
                    const uint32_t slot=inst.DiffuseTextureSlot;
                    if (slot && slot<=Protocol::MaxTextureSlots && textureSizes[slot-1] &&
                        !(inst.Surface & (Protocol::SurfaceFlags::Opaque|Protocol::SurfaceFlags::LodTransition)) &&
                        !(inst.Flags & (Protocol::InstanceFlags::Layer|Protocol::InstanceFlags::ThinGlass)))
                        opacitySlots.try_emplace(inst.Id,slot);
                }

            uint8_t* dynMapped = nullptr;
            uint64_t dynScratchCursor = 0;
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
            for (const auto& job : poses.jobs)
            {
                auto& bottom = *job.target;
                if (job.copy) std::memcpy(dynMapped + job.offset,job.palette,job.bones * 48u);
                else sharedPaletteBytes += job.bones * 48u;
                skinDispatches.push_back({bottom.indexBuffer.Get(),bottom.vertexBuffer.Get(),
                    dynamicUpload->GetGPUVirtualAddress()+job.offset,bottom.vertices,bottom.indices,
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
                UpdateBottom(bottom,dynScratchCursor);
                bottom.pose.assign(job.palette,job.palette + job.bones * 48u);
                bottom.deform = job.deform;
                updatedBottoms.push_back(&bottom);
                ++updatedPoses;
            }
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
                    resident = BuildBottom(upload,requiredBytes);
                    if (resident) added.push_back(&bottoms.at(mesh.Id));
                    newBottoms += resident;
                    rejectedMeshes += !resident;
                }
                shared->MeshResults[shared->MeshResultCount++] = { mesh.Id, requiredBytes, resident ? 1u : 0u };
            }
            residentBytes -= retiredBytes;
            residentStorefrontBytes -= retiredStorefrontBytes;
            if (dynMapped)
                dynamicUpload->Unmap(0, nullptr);
            if (newBottoms || !updatedBottoms.empty())
                Barrier(nullptr);

            const size_t baseAdded = added.size();
            PrepareDetail(added);
            const bool pageUpload = added.size()!=baseAdded;
            UploadAttributes(added, updatedBottoms);

            void* mapped = nullptr;
            void* metaMapped = nullptr;
            const D3D12_RANGE noRead{ 0, 0 };
            // Upload-only requests have no TLAS slot. A pinned static suffix can
            // still be reused if its input is identical and the prefix is dense.
            const auto dynamic = detail.dynamic;
            const auto total = detail.active ? uint32_t(detail.expanded.size()) : shared->InstanceCount;
            sceneInput = detail.active ? detail.expanded.data() : shared->Instances;
            const auto* prefixBegin = sceneInput;
            const auto dense = [&](const auto& inst) {
                const auto role = detail.active ? detail.roles[&inst-prefixBegin] : 0;
                const bool page = role==1 || role==2;
                return !inst.ResidencyOnly() && (page ? detail.pages : bottoms).contains(inst.Id);
            };
            // Feedback can change topology even on a producer motion packet.
            const bool canonical = !(RasterDisabled() & Protocol::RasterDisable::DetailKeys);
            const bool sameKeys = canonical==canonicalDetail;
            canonicalDetail = canonical;
            const bool sameLayout = detail.layout==detail.previousLayout;
            const bool motionPacket = sameKeys && shared->MotionOnly && sameLayout;
            const auto* fixed = prefixBegin + dynamic;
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
            const bool motion = motionPacket && sameOrdering && !evicted && !staticDiffuseChanged && !newBottoms && !pageUpload &&
                dynamic <= total && comparable && previousDynamicCount == dynamic &&
                std::all_of(prefixBegin,fixed,dense);
            const bool ordered = options.stableSlots;
            staticReject = unsigned(!shared->MotionOnly) | (unsigned(!sameLayout)<<1) |
                (unsigned(evicted)<<2) | (unsigned(staticDiffuseChanged)<<3) |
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
                reuseStatic = sameKeys && sameTail && comparable && !newBottoms && !pageUpload && !staticDiffuseChanged && !evicted &&
                    !(disabled & (Protocol::PerfDisable::StableVisibility | Protocol::PerfDisable::EmitterGeometry)) &&
                    std::all_of(prefixBegin,fixed,dense);
                if (ordered)
                {
                    const bool movedTail = !geometryChanged && dynamic != previousDynamicCount &&
                        total > dynamic && oldSize == previousDynamicCount + (total-dynamic) &&
                        !(disabled & Protocol::PerfDisable::StableVisibility);
                    if (movedTail)
                    {
                        // Footprints are independent of slot IDs and actor order.
                        // Recheck descriptors and material bindings even on a hit.
                        reuseFootprints = sameKeys && sameLayout && !staticDiffuseChanged &&
                            !newBottoms && !pageUpload && !evicted && placedInstances + previousStaticPins == oldSize;
                        MoveWorldSlots(slotOrder,slotKeys,previousDynamicCount,dynamic);
                        ++shiftedTails;
                    }
                    else
                    {
                        slotOrder.resize(total);
                        slotKeys.resize(total);
                    }
                    assigned.resize(total);
                    OrderRange(0,dynamic,0,(std::min)(previousDynamicCount,oldSize),false);
                    if (reuseStatic) ++staticReuses;
                    if (!sameTail && !movedTail)
                    {
                        OrderRange(dynamic,total,previousDynamicCount,oldSize,true);
                        staticPacket.assign(fixed,fixed+(total-dynamic));
                    }
                }
                else
                {
                    slotOrder.clear();
                    slotKeys.clear();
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
            const bool consecutive = lastMotionFrame + 1u == shared->Frame.FrameIndex;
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
            // Merge small holes. Bound the number of copies even on fragmented packets.
            struct Span { uint32_t start, end; };
            Span ranges[24]{};
            unsigned rangeCount = 0;
            uint32_t placed = 0;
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
                    staticDiffuse.reset();
                    footprints.clear();
                    fixedReceivers.valid=false;
                    gridCached = false;
                }
            }
            glassBounds[1].clear();
            emissionControls.Begin(reuseStatic);
            const auto writeCount = reuseStatic ? dynamic : total;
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
                if (instance.ResidencyOnly())
                {
                    ++pinnedSlots;
                    if (i >= dynamic) ++previousStaticPins;
                    continue;
                }
                const auto role = detail.active ? detail.roles[i] : 0;
                const bool page = role==1 || role==2;
                auto& pool = page ? detail.pages : bottoms;
                const auto found = pool.find(instance.Id);
                if (found == pool.end())
                {
                    ++missingSlots;
                    continue;
                }
                if (preserveSlots && slotNumber != placed) ++slotFills;
                D3D12_RAYTRACING_INSTANCE_DESC desc{};
                std::memcpy(desc.Transform, instance.Transform, sizeof(desc.Transform));
                desc.InstanceID = placed;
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
                    box.key = 2166136261u;
                    for (auto word : std::bit_cast<std::array<uint32_t,sizeof(instance)/4>>(physical))
                        box.key = (box.key ^ word)*16777619u;
                    if (instance.DiffuseTextureSlot && instance.DiffuseTextureSlot <= coverage.size())
                    {
                        staticDiffuse.set(instance.DiffuseTextureSlot-1);
                        box.key ^= coverage[instance.DiffuseTextureSlot-1].version * 0x85ebca6bu;
                    }
                    for (int a=0; a<3; ++a)
                    {
                        const auto& m = desc.Transform[a];
                        box.lo[a] = box.hi[a] = m[3];
                        for (int k=0; k<3; ++k)
                        {
                            float u = m[k]*found->second.bounds[0][k], v = m[k]*found->second.bounds[1][k];
                            box.lo[a] += std::min(u,v);
                            box.hi[a] += std::max(u,v);
                        }
                    }
                }
                desc.InstanceMask = (instance.Flags & Protocol::InstanceFlags::Layer) ? 0x10 :
                    (instance.Flags & Protocol::InstanceFlags::ThinGlass) ? 0x08 : storefront ? 0x02 : ((emissiveOnly ? 0 : 0x01) | (emissive ? 0x04 : 0));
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
                if (storefront && !found->second.dynamic)
                {
                    auto& box = glassBounds[i < dynamic].emplace_back();
                    for (int j = 0; j < 8; ++j)
                        for (int r = 0; r < 3; ++r)
                        {
                            const auto& m = desc.Transform[r];
                            float x = m[3];
                            for (int k = 0; k < 3; ++k)
                                x += m[k] * found->second.bounds[(j >> k) & 1][k];
                            box.corners[j][r] = x;
                        }
                }
                if (storefront || emissive || found->second.cutout ||
                    (instance.Flags & (Protocol::InstanceFlags::StaticArchitecture | Protocol::InstanceFlags::StaticProp)) == 0)
                    desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                else
                {
                    // DXR evaluates triangle facing in object space, even with a mirrored instance transform.
                    const auto& a = instance.Transform[0];
                    const auto& b = instance.Transform[1];
                    const auto& c = instance.Transform[2];
                    const float determinant = a[0] * (b[1] * c[2] - b[2] * c[1]) -
                        a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
                    if (determinant < 0.0f)
                        desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE;
                }
                // A producer can reuse an opaque BLAS for a thin sheet. The
                // mixed world query must see the sheet as a candidate, never
                // commit it as the solid surface behind the refracted ray.
                const bool fading = (instance.Surface & Protocol::SurfaceFlags::LodTransition) != 0;
                if (fading) lodTransitions[i < dynamic] = true;
                if ((desc.InstanceMask & 8u) || fading)
                    desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
#ifdef FF_DXR_OMM
                const auto omm=found->second.opacitySlot;
                if (omm && (instance.DiffuseTextureSlot!=omm || coverage[omm-1].version!=found->second.opacityVersion ||
                    (instance.Surface & (Protocol::SurfaceFlags::Opaque|Protocol::SurfaceFlags::LodTransition)) ||
                    (instance.Flags & (Protocol::InstanceFlags::Layer|Protocol::InstanceFlags::ThinGlass))))
                    desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_DISABLE_OMMS;
#endif
                desc.AccelerationStructure = found->second.result->GetGPUVirtualAddress();

                // A released allocation can be reused at the same GPU address.
                const bool replaced = placed < placedInstances && previousMeshes[placed] != instance.Id;
                // Recompute subset offsets when the actor count changes,
                // but upload only changed descriptors. An exposed slot may
                // contain padding in an older rotating buffer.
                const bool exposed = placed >= placedInstances;
                const bool different = exposed || replaced || std::memcmp(&previousDescs[placed],&desc,sizeof(desc));
                previousMeshes[placed] = instance.Id;
                if (different)
                {
                    blockRevision[placed / DescsPerBlock] = revision;
                    if (exposed || std::memcmp(reinterpret_cast<const uint8_t*>(&previousDescs[placed])+48,
                        reinterpret_cast<const uint8_t*>(&desc)+48,16))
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
                if (found->second.dynamic) found->second.instanceMasks |= desc.InstanceMask;
                const uint32_t slot = instance.DiffuseTextureSlot;
                const uint32_t texSlot = slot && slot <= Protocol::MaxTextureSlots && textureSizes[slot - 1] ? slot : 0;
                if ((desc.InstanceMask & 4u) && texSlot && (instance.Flags & Protocol::MaterialTraits::ControlledEmitter))
                    emissionControls.Add(instance,coverage[texSlot-1].version,i < dynamic);
                InstanceMeta meta{};
                const auto& bottom = found->second;
                // Both pane masks share one conservative visibility grid.
                if (desc.InstanceMask & (14u | 16u))
                {
                    QueryBox box{};
                    box.kind = (desc.InstanceMask & 16u) ? 2u : (desc.InstanceMask & 10u) ? 0u : 1u;
                    WorldBounds(bottom,desc.Transform,box);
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
                const auto tris = static_cast<uint32_t>(bottom.normals.size());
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
                meta.colorOffset = bottom.colors ? meta.uvOffset + tris * 3 : 0;
                meta.tangentOffset = bottom.tangents ? meta.uvOffset + tris * (bottom.colors ? 6 : 3) : 0;
                if (bottom.poseFlags & Bottom::TangentPairs)
                    meta.tangentOffset = meta.triangleOffset + tris + ((bottom.poseFlags & Bottom::Corners) ? tris*3u : 0u);
                if (bottom.poseFlags & Bottom::Corners)
                    meta.motionAndNormals = (meta.triangleOffset + tris) << 1;
                else if (bottom.smoothOffset)
                    meta.motionAndNormals = (meta.uvOffset + bottom.smoothOffset) << 1;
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
                meta.materialSlots = instance.MaterialSlots;
                std::memcpy(meta.current, instance.Transform, sizeof(meta.current));
                meta.surface = instance.Surface;
                if (!bottom.cutout && !bottom.emissive && (meta.surface & Protocol::SurfaceFlags::LodTransition))
                    meta.surface |= Protocol::SurfaceFlags::Opaque;
                meta.layers = instance.Layers;
                meta.tint = instance.Tint;
                // Rigid owner and skinned damage share the same metadata word.
                meta.damage = (instance.Flags & Protocol::InstanceFlags::DynamicRigid) ? instance.Owner : instance.Damage;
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
                const bool maskedFinish = instance.MaskedFinish();
                if (maskedFinish) meta.extraFlags |= 16u;
                meta.extraFlags |= instance.SpecularWeightExponent() << 5;
                meta.meshSlot = (coating || maskedFinish || emissive || (instance.Surface & Protocol::SurfaceFlags::Pbr) || (desc.InstanceMask & (8u | TopPlan::MediumMask | TopPlan::ReflectorMask))) ?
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
                        std::memcpy(meta.previous, lastTransforms[j].Transform, sizeof(meta.previous));
                        meta.motionFrame = shared->Frame.FrameIndex;
                        meta.motionAndNormals |= 1u;
                    }
                }
                if (placed >= known || std::memcmp(&meta, &residentMeta[placed], sizeof(meta)) != 0)
                {
                    residentMeta[placed] = meta;
                    if (!rangeCount)
                        ranges[rangeCount++] = {placed,placed+1};
                    else
                    {
                        // Keep the largest gaps instead of uploading the entire tail
                        // once a burst of small changes exhausts the copy budget.
                        const auto gap = placed-ranges[rangeCount-1].end;
                        if (sparse && gap > 32 && rangeCount == std::size(ranges))
                        {
                            unsigned join = rangeCount;
                            auto smallest = gap;
                            for (unsigned j = 1; j < rangeCount; ++j)
                            {
                                const auto hole = ranges[j].start-ranges[j-1].end;
                                if (hole < smallest) { smallest = hole; join = j; }
                            }
                            if (join < rangeCount)
                            {
                                ranges[join-1].end = ranges[join].end;
                                for (unsigned j = join+1; j < rangeCount; ++j) ranges[j-1] = ranges[j];
                                --rangeCount;
                            }
                        }
                        if (sparse && gap > 32 && rangeCount < std::size(ranges))
                            ranges[rangeCount++] = {placed,placed+1};
                        else
                            ranges[rangeCount-1].end = placed+1;
                    }
                }
                if (shared->Frame.Flags & Protocol::ReflectionFlags::Profile)
                {
                    const uint32_t kind=instance.Flags&15u;
                    auto& g=changedGroups[kind ? std::bit_width(kind)-1u : 4u];
                    ++g.instances;
                    g.triangles+=bottom.indices/3u;
                    g.moving+=i<dynamic;
                    g.pages+=page;
                }
                ++placed;
            }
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
            lastMotionFrame = shared->Frame.FrameIndex;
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
            if (rangeCount)
            {
                Check(metaUpload->Map(0, &noRead, &metaMapped), "could not map instance metadata upload");
                auto* metaDst = static_cast<InstanceMeta*>(metaMapped);
                for (unsigned j = 0; j < rangeCount; ++j)
                {
                    const auto [start,end] = ranges[j];
                    const size_t size = (end-start)*sizeof(InstanceMeta);
                    std::memcpy(metaDst+start, residentMeta.data()+start, size);
                    dirtyBytes += size;
                }
                metaUpload->Unmap(0, nullptr);
                metaBytes += dirtyBytes;
                metaCopies += rangeCount;
            }
            if (reuseStatic)
            {
                placed = placedInstances;
                storefronts += staticStorefronts;
                emissives += staticEmissives;
            }
            if (dirtyBytes)
            {
                Transition(metaBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                for (unsigned j = 0; j < rangeCount; ++j)
                {
                    const auto [start,end] = ranges[j];
                    const uint64_t offsetBytes = uint64_t(start)*sizeof(InstanceMeta);
                    list->CopyBufferRegion(metaBuffer.Get(), offsetBytes, metaUpload.Get(), offsetBytes,
                        uint64_t(end-start)*sizeof(InstanceMeta));
                }
                Transition(metaBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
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
            if (placed && buildMain)
            {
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
                const bool canUpdate = stableTop ? sameLayout && !churn :
                    motion && !membershipChanged && priorWorldCount == worldCount && previousSize == nextSize;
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
                tlasPoolSize = nextSize;
                build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                build.Inputs.NumDescs = nextSize;
                build.Inputs.InstanceDescs = worldCount ?
                    compactInstances->GetGPUVirtualAddress() + InstanceBytes : instances->GetGPUVirtualAddress();
                build.DestAccelerationStructureData = top->GetGPUVirtualAddress();
                build.ScratchAccelerationStructureData = topScratch->GetGPUVirtualAddress();
                list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
                Barrier(top.Get());
            }
            if (placed && dirty) BuildSubsets(plan.build,refitShadow);
            if (buildQueries)
            {
                list->EndQuery(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 2);
                list->ResolveQueryData(buildQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase, 3, buildResults.Get(), queryBase * 8ull);
            }
            Check(list->Close(), "could not close scene build");
            if (pageUpload || (placed && dirty) || dirtyBytes || newBottoms || !updatedBottoms.empty() || evicted || shared->TextureBytes > 0)
            {
                if (pendingCopyWait && copyFence)
                {
                    Check(queue->Wait(copyFence.Get(), pendingCopyWait), "could not wait for scene uploads");
                    pendingCopyWait = 0;
                }
                ID3D12CommandList* lists[] = { list.Get() };
                queue->ExecuteCommandLists(1, lists);
                Check(queue->Signal(fence.Get(), ++fenceValue), "could not signal scene build");
                packetDone = fenceValue;
                buildTrace[packetIndex] = { shared->Frame.FrameIndex, sceneEpoch, shared->Serial, traceWriter,
                    packetDone, newBottoms, uint32_t(updatedBottoms.size()), placed, tlasPoolSize,
                    subsetCounts[0], subsetCounts[1], shadowCount, gatherMask, mainAction };
            }
            placedInstances = placed;
            placedStorefronts = storefronts;
            placedEmissive = emissives;
            shared->BuiltInstances = placed;
            shared->ResidentMeshes = static_cast<uint32_t>(bottoms.size());
            return newBottoms;
        }
    };
}
