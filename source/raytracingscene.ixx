module;

#include <common.hxx>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cctype>
#include <charconv>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <dxgi1_4.h>
#include <format>
#include <functional>
#include <intrin.h>
#include <list>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <raytracing_scene_protocol.hpp>
#include <vehicle_lamps.hpp>
#include <vehicle_plates.hpp>
#include <script_display.hpp>
#include <interior_visibility.hpp>
#include <building_swaps.hpp>
#include <ticker_capture.hpp>
#include <skin_binding.hpp>
#include <renderer/writer.hpp>
#include <renderer/residency.hpp>
#include <renderer/acceleration.hpp>
#include <renderer/emission.hpp>
#include <renderer/sprites.hpp>
#include <renderer/water.hpp>
#include <dxr_instance_index.hpp>
#include <surface_atlas.hpp>
#include <surface_catalog.hpp>
#include <string>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <optional>
#include <unordered_set>
#include <vector>
#include "FusionLog.hpp"
#include "carmirrorstable.hxx"
#include "nightshadows/ShadowAllocationCE.hpp"
#include "nightshadows/ShadowFloatingPointState.hpp"

export module raytracingscene;

import common;
import natives;
import comvars;
import entityclass;
import inireload;
import upscaler;
import drawcapture;
import framehistory;
import cpuscopes;
import settings;
import nightshadows;
import renderskip;
import coronas;
import vtablepatch;
import procedural;
import vehiclepaint;
import firstperson;
import carmirrors;

namespace
{
    using Vector = rage::Vector3;

    float Dot(const Vector& a, const Vector& b)
    {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    Vector Cross(const Vector& a, const Vector& b)
    {
        return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
    }

    struct SkinVertex
    {
        uint8_t weights[4];
        uint8_t bones[4]; // resolved crSkeleton bone indices
    };

    struct SkinMatrix { float m[4][3]{}; };
    static_assert(sizeof(SkinVertex) == 8 && sizeof(SkinMatrix) == 48);

    using BoneMask = std::bitset<SceneSkin::MaxBones>;

    struct SignMaterial
    {
        uintptr_t shader = 0, params = 0;
        uint8_t u = 0xff, v = 0xff, gain = 0xff;
        bool Bound() const
        {
            return shader && params && u < 32 && v < 32 && gain < 32;
        }
    };

    struct Mesh
    {
        uint64_t id = 0;
        std::vector<std::array<float, 3>> positions;
        std::vector<uint32_t> indices;
        std::vector<uint32_t> uvs; // half2 or UNORM16x2 per vertex
        bool unitUV = false;
        std::vector<uint32_t> normals; // object-space oct32, independent of UV1 and RGBA
        uint8_t normalType = D3DDECLTYPE_UNUSED;
        std::vector<uint32_t> colors; // RGBA8, or secondary half2 for vehicle overlays
        std::vector<SkinVertex> skin; // empty if unskinned
        uint8_t buildingBone = 0;
        BoneMask influences; // live skeleton indices after the geometry palette lookup
        bool FitsSkeleton(size_t count) const
        {
            return skin.size() == positions.size() && influences.any() && (influences >> count).none();
        }
        std::array<uint32_t, 3> storefrontTriangle{}; // largest triangle, for visibility priority
        uint32_t albedoRgb8 = 0x00787878u;
        uint32_t pbr = 0;
        uintptr_t normalTexture = 0, specTexture = 0;
        bool plate = false;
        uintptr_t plateLetters = 0;
        uintptr_t paintShader = 0; // identity only, matched against the current vehicle effect
        uint32_t paintParameter = 0;
        float paintCoverage = 1.f;
        uintptr_t dirtTexture = 0, liveryTexture = 0, damageTexture = 0;
        uint32_t surface = 0, tint = 0;
        uintptr_t diffuseParameter = 0; // sampler pointer in the native material parameter array
        uintptr_t grcTexture = 0; // resolved grcTexturePC*, decoded on render thread in Publish()
        bool scriptDisplay = false;
        bool ticker = false;
        bool cutout = false;
        bool decal = false;
        bool emitterCover = false;
        bool maskedFinish = false;
        uint8_t specularWeightExponent = 0;
        bool reflector = false;
        bool printedSheet = false;
        bool vertexTint = false;
        bool storefront = false;
        bool emissive = false;
        bool emissiveNight = false;
        bool window = false;
        bool facade = false;
        uint32_t materialFlags = 0;
        bool emissiveOnly = false;
        bool signalDisc = false;
        uint32_t additiveBlend = 0;
        float emissiveMultiplier = 1.0f;
        SignMaterial signMaterial;
        std::array<float, 3> signalAxis{}; // local X of a traffic head in model space
        bool IsSignal() const { return emissiveOnly && signalAxis != std::array<float, 3>{}; }
    };

    struct Instance
    {
        std::shared_ptr<const Mesh> mesh;
        std::shared_ptr<const std::vector<SkinMatrix>> palette;
        uint64_t placementSet = 0;
        bool incomplete = false;
        uint64_t dynamicMeshId = 0;
        bool deform = false;
        bool playerHead = false;
        bool lensGlass = false;
        uint32_t reflectorOptics = 0;
        uint32_t contact = 0;
        float waterZ = 0;
        uintptr_t overrideTexture = 0; // per-instance grcTexturePC* (e.g. CCustomShaderEffectPed component diffuse)
        uintptr_t owner = 0;
        uint32_t part = 0;
        uintptr_t sourceEntity = 0;    // non-zero for cached CDummyObject instances (filtered if an active CObject replaces it)
        float objectToWorld[3][4]{}; // rows as used by D3D12_RAYTRACING_INSTANCE_DESC
        uint32_t flags = 0;
        uint32_t colorRgb8 = 0; // non-zero overrides mesh albedo (e.g. CVehicle primary paint color)
        uint32_t surfaceOverride = 0;
        bool detailedTexture = false;
        bool closeTexture = false;
        uint16_t signTrack = 0;
        uint16_t modelIndex = UINT16_MAX; // CPU only, for the material inspector

        Vector WorldVertex(uint32_t index) const
        {
            const auto& p = mesh->positions[index];
            const auto& m = objectToWorld;
            return Vector{
                p[0] * m[0][0] + p[1] * m[0][1] + p[2] * m[0][2] + m[0][3],
                p[0] * m[1][0] + p[1] * m[1][1] + p[2] * m[1][2] + m[1][3],
                p[0] * m[2][0] + p[1] * m[2][1] + p[2] * m[2][2] + m[2][3]
            };
        }

        bool operator==(const Instance& other) const
        {
            return placementSet == other.placementSet && incomplete == other.incomplete &&
                signTrack == other.signTrack && owner == other.owner && part == other.part && mesh == other.mesh && dynamicMeshId == other.dynamicMeshId &&
                contact == other.contact && waterZ == other.waterZ && deform == other.deform && palette == other.palette && overrideTexture == other.overrideTexture &&
                playerHead == other.playerHead && lensGlass == other.lensGlass && reflectorOptics == other.reflectorOptics &&
                surfaceOverride == other.surfaceOverride && flags == other.flags && colorRgb8 == other.colorRgb8 &&
                detailedTexture == other.detailedTexture && closeTexture == other.closeTexture &&
                std::memcmp(objectToWorld, other.objectToWorld, sizeof(objectToWorld)) == 0;
        }
    };

    struct WindowPanel
    {
        Vector center, tangent;
        float halfWidth, halfHeight;
        bool night;
        uint64_t meshId;
        float strength, verticalSign;
        uint32_t cornerUV, acrossUV, verticalUV;
        bool shadowOnly;
    };

    using WindowList = std::vector<WindowPanel>;

    struct VehicleDimmers
    {
        uintptr_t entity;
        uint16_t model;
        std::array<float, 15> channels;
        bool operator==(const VehicleDimmers&) const = default;
    };

    using SignUV = std::array<float, 6>;

    using VehicleLamps = RayTracingSceneProtocol::VehicleLamps;

    struct Snapshot
    {
        std::shared_ptr<const std::vector<Instance>> world;
        std::shared_ptr<const WindowList> windows;
        uint32_t enclosedInterior = 0;
        int enclosedRoom = 0;
        uint32_t swapRevision = 0;
        size_t worldCount = 0;
        size_t poseBytes = 0;
        size_t Size() const { return instances.size() + worldCount; }
        const Instance& At(size_t i) const
        {
            return i < instances.size() ? instances[i] : (*world)[i - instances.size()];
        }
        std::vector<Instance> instances;
        std::vector<std::pair<uint64_t,std::array<float,3>>> missingOwners;
        std::vector<VehicleDimmers> dimmers;
        std::vector<VehicleLamps> lamps;
        std::vector<SignUV> signUV;
        uint64_t geometrySerial = 0;
        uint32_t sceneEpoch = 0;
        bool includeBuildings = true;
        bool hidePlayerHead = false;
        RayTracingSceneProtocol::WaterGrid water{}, nearWater{};
    };

    // These are the same RAGE drawable and buffer layouts used by ShadowMeshMerge. Copy the CPU data retained for
    // resetting the device. Taking geometry from building, object and vehicle pools makes the result independent of draw calls.
    namespace Protocol = RayTracingSceneProtocol;
    constexpr size_t CopyBudget = Protocol::GeometryCapacity - sizeof(Protocol::Geometry);
    constexpr size_t CacheBudget = 96u << 20;
    // Bounded headroom for streamed body parts and attachments when a
    // building refresh fills the regular cache or copy allowance.
    constexpr size_t PedCacheReserve = 16u << 20;
    constexpr size_t PedCopyReserve = 1u << 20;
    constexpr uint16_t ModelCount = 31000;
    constexpr uint64_t CollectionInterval = 0;
    constexpr uint64_t UnusedLifetime = 5000;
    constexpr float CloseTextureRadiusSquared = 48.0f * 48.0f;
    constexpr float DetailedTextureRadiusSquared = 120.0f * 120.0f;
    constexpr float DetailedBuildingRadiusSquared = 100.0f * 100.0f;

    std::mutex farHorizonMutex;
    struct FarHorizonData
    {
        std::vector<Protocol::FarVertex> vertices;
        std::vector<uint32_t> indices;
        uint32_t serial = 0;
        uint64_t lastBuild = 0;
        float centre[3]{};
    } farHorizonData;

    // CPU-only transformed vertices of the last packed horizon. Entries
    // retain no streamed pointers. A new mesh ID or transform dirties one part.
    struct HorizonPart
    {
        uint64_t meshId = 0;
        float rows[3][4]{};
        std::vector<Protocol::FarVertex> vertices;
    };
    using HorizonSector = std::unordered_map<uintptr_t,std::vector<HorizonPart>>;
    std::unordered_map<uint64_t,HorizonSector> horizonSectors;

    uint32_t PackFarNormal10(float nx, float ny, float nz)
    {
        auto q = [](float v) -> uint32_t {
            const int s = std::clamp(int(std::round(v * 511.0f)), -511, 511);
            return static_cast<uint32_t>(s & 0x3FF);
        };
        return q(nx) | (q(ny) << 10u) | (q(nz) << 20u);
    }

    // The game thread publishes an immutable copy for the render thread, independent of streamed resource lifetime.
    std::atomic<std::shared_ptr<const Snapshot>> published;
    std::atomic<bool> reflectionsEnabled{ false };
    std::atomic<bool> helperReady{ false };
    std::atomic<bool> helperUnavailable{ false };
    std::atomic<float> activeRadius{ 200.0f };
    std::atomic<bool> traceBuildings{ true };
    std::atomic<bool> profileRays{ false };
    std::atomic<uint32_t> hybridBudgetMs{20}, pathBudgetMs{24};
    std::atomic<uint32_t> cameraSampling{Protocol::CameraSampling::Interactive};
    std::atomic<uint32_t> recordFrames{0};
    std::atomic<uint32_t> disabledOptimizations{ 0 }, disabledQuality{ 0 }, disabledRaster{ 0 };
    std::atomic<bool> legacyFog{ false };
    std::atomic<uint32_t> blasBudgetMiB{ Protocol::DefaultBlasBudgetMiB };
    bool debugSceneLog = false;
    bool vertexNormals = true, dynamicNormals = true;
    uint64_t nextCollection = 0;
    uint64_t nextLog = 0;
    uint64_t nextMeshId = 0;
    uint32_t sceneEpoch = 1;
    SceneSkin::MeshUsage cacheUsage;
    std::atomic<size_t> reportedTextureCount{ 0 };
    std::atomic<size_t> reportedTextureBytes{ 0 };

    // Render-thread frame parameters set by Temporal right before Upscaler::Evaluate.
    Protocol::FrameData currentFrame{};
    uint32_t currentRasterOptions = 0;

    struct PriorityPlane
    {
        Vector normal{};
        float offset = 0.0f;
    };

    struct PriorityFrustum
    {
        std::array<PriorityPlane, 5> planes{};
        size_t count = 0;
    };

    struct PriorityCamera
    {
        PriorityFrustum frustum;
        Vector eye{};
        bool independent = false;
        bool interior = false;
        bool storefronts = false;
        bool adaptive = false;
        float lodPressure = 0.f;
        bool water = false;
    };
    std::mutex priorityCameraMutex;
    PriorityCamera priorityCamera;
    struct CasterRegion { float center[3], radiusSquared; };
    std::vector<CasterRegion> priorityCasters;
    std::array<PriorityFrustum, 2> priorityReflections{};

    // The main-view draw loop and DXR publication both run on the render thread.
    uint32_t drawnLightFrame = 0;
    float headlightSpacing = 0.65f;
    std::vector<Protocol::Light> drawnLights;
    // The game thread snapshots the pre-cull list while building its draw commands.
    std::mutex lightMutex;
    std::array<Vector,16> fireSamples{};
    unsigned fireCount=0;
    float blastEvents[8][4]{};
    unsigned blastSerial=0;
    std::mutex blastMutex;

    void CollectWaterBlasts(uint64_t now,const float* centre)
    {
        static uint64_t next=0;
        if (now<next) return;
        next=now+65;
        std::array<Vector,16> samples;
        unsigned count;
        {
            std::lock_guard lock(lightMutex);
            samples=fireSamples;
            count=fireCount;
            fireCount=0;
        }
        static uint64_t seen[8]{};
        for (unsigned i=0;i<count;++i)
        {
            const auto& p=samples[i];
            const float dx=p.x-centre[0], dy=p.y-centre[1];
            if (!(dx*dx+dy*dy<105*105 && std::abs(p.z)<200)) continue;
            float z=0;
            if (!Natives::GetWaterHeightNoWaves(p.x,p.y,p.z,&z) || !(std::abs(p.z-z)<5.f)) continue;
            bool matched=false;
            for (int type=0;type<=12 && !matched;++type)
                matched=Natives::IsExplosionInSphere(type,p.x,p.y,p.z,5.f);
            if (!matched) continue;
            std::lock_guard lock(blastMutex);
            bool duplicate=false;
            for (int j=0;j<8;++j)
            {
                const float x=p.x-blastEvents[j][0],y=p.y-blastEvents[j][1];
                if (now-seen[j]<900 && x*x+y*y<9.f) duplicate=true;
            }
            if (duplicate) continue;
            const auto slot=blastSerial%8;
            blastSerial=blastSerial%16777208u+1;
            auto& e=blastEvents[slot];
            e[0]=p.x; e[1]=p.y; e[2]=z; e[3]=float(blastSerial);
            seen[slot]=now;
        }
    }

    struct SirenPosition { float xyz[3]; uint32_t frame; };
    std::mutex sirenLock;
    std::array<SirenPosition, 256> sirenPositions{};
    uint32_t sirenCursor = 0;
    struct EmergencyLights
    {
        float positions[128][3];
        unsigned count;
    };
    // The draw-list allocator owns raw commands. Keep owning objects in a bounded
    // queue so a discarded list cannot leak a snapshot or bind another list's lights.
    struct SceneSubmission
    {
        uint64_t serial = 0;
        std::shared_ptr<const Snapshot> snapshot;
        std::vector<rage::CLightSource> lights;
        EmergencyLights flashes{};
        std::vector<SirenPosition> emitters;
        bool hidePlayerHead = false;
        uint32_t signals = 0;
    };
    std::array<SceneSubmission, 4> pendingScenes;
    SceneSubmission renderedScene;
    uint32_t renderedFrame = 0;
    uint64_t matchedFrames = 0, unmatchedFrames = 0;

    bool HasSubmission(uint32_t frame)
    {
        return renderedScene.serial && renderedFrame == frame;
    }

    class BindSceneDC final : public CBaseDC
    {
    public:
        uint64_t serial;
        explicit BindSceneDC(uint64_t id) : serial(id) {}
        int32_t GetSize() override { return sizeof(BindSceneDC); }
        void DrawCommand() override
        {
            std::shared_ptr<const Snapshot> retired;
            {
                std::lock_guard lock(lightMutex);
                auto& slot = pendingScenes[serial % pendingScenes.size()];
                if (slot.serial != serial) return;
                retired = std::move(renderedScene.snapshot);
                std::swap(renderedScene, slot);
                renderedFrame = FrameHistory::Frame();
                slot.serial = 0;
            }
        }
    };
    float lastCameraPos[3]{};
    std::atomic<float> capturedNightEmission{-1.0f};
    std::atomic<uint64_t> capturedNightAt{0};

    // Pointer to g_DwdStore (CPool<pgDictionary<rmcDrawable>*>**), resolved at init from RenderPed.
    uintptr_t pDwdStoreGlobal = 0;

    struct SignTrack
    {
        uintptr_t entity, controller, shader;
        uint16_t model, slot;
    };

    struct BuildingPart
    {
        Instance instance;
        int32_t handle;
    };

    // Cached static world instances including the rigid shells of animated buildings.
    struct StaticCache
    {
        std::vector<Instance> instances;
        std::vector<Instance> storefronts;
        std::vector<BuildingPart> movingParts;
        std::vector<int32_t> movingRoots; // generation-checked handles in the ordinary building pool
        std::vector<SignTrack> signTracks;
        std::shared_ptr<const std::vector<Instance>> filtered;
        std::shared_ptr<const WindowList> windows;
        std::unordered_set<uintptr_t> replacements;
        std::unordered_map<uintptr_t, uint64_t> visibleUntil;
        float centre[3]{};
        Vector eye{};
        float radius = 0.0f;
        uint64_t lastRefresh = 0;
        uint32_t buildings = 0;
        uint32_t dummyObjects = 0;
        uint32_t lodParents = 0;
        uint32_t buildingsReplacedByLod = 0;
        uint32_t enclosedInterior = 0;
        GtaIV::BuildingSwaps swaps;
        bool includeBuildings = true;
        bool valid = false;
    };
    StaticCache staticCache;

    struct DynamicMeshKey
    {
        uintptr_t entity;
        uint64_t baseMeshId;
        bool operator==(const DynamicMeshKey&) const = default;
    };
    struct DynamicMeshKeyHash
    {
        size_t operator()(const DynamicMeshKey& k) const
        {
            return (k.entity * 2654435761u) ^ size_t(k.baseMeshId * 11400714819323198485ull);
        }
    };
    struct DynamicMeshEntry
    {
        uint64_t id;
        uint64_t lastUsed;
    };
    std::unordered_map<DynamicMeshKey, DynamicMeshEntry, DynamicMeshKeyHash> pedDynamicIds;
    struct PosePriority { std::array<float,3> position; float motion; };
    std::unordered_map<uintptr_t,PosePriority> lastPosePriority, nextPosePriority;

#include "dxrtexturewrites.inl"
    namespace TargetReads { void Reset(); }

    struct TextureKey
    {
        uintptr_t texture;
        uintptr_t d3d;
        uintptr_t pixels;
        bool lens;
        bool display = false;
        bool operator==(const TextureKey&) const = default;
    };

    struct TextureKeyHash
    {
        size_t operator()(const TextureKey& key) const
        {
            return (key.texture >> 4) ^ (key.d3d * 16777619u) ^ (key.pixels >> 4) ^ size_t(key.lens) ^ (size_t(key.display) << 1);
        }
    };

    // Render-thread only. An atlas can be shared by different signs with independent phases.
    struct SignKey
    {
        uintptr_t texture;
        uint32_t primitives;
        int x, y, z;
        bool operator==(const SignKey&) const = default;
    };
    struct SignHash
    {
        size_t operator()(const SignKey& key) const
        {
            return (key.texture >> 4) ^ key.primitives * 16777619u ^ uint32_t(key.x) * 73856093u ^
                uint32_t(key.y) * 19349663u ^ uint32_t(key.z) * 83492791u;
        }
    };
    SignKey MakeSignKey(uintptr_t texture, uint32_t primitives, float x, float y, float z)
    {
        const auto quantize = [](float v) { return std::isfinite(v) && std::abs(v) < 100000.f ? int(std::round(v * 16.f)) : 0; };
        return {texture, primitives, quantize(x), quantize(y), quantize(z)};
    }
    struct SignBinding
    {
        SignKey key;
        uintptr_t parameter;
        SignMaterial material;
        uint16_t track;
        bool display = false;
    };
    struct DisplayBinding
    {
        SignKey key;
        uint16_t model;
        size_t row;
        uint32_t revision;
        GtaIV::ScriptDisplay::Visibility visibility;
        bool publishedHidden = false;
    };
    struct SignSample
    {
        Protocol::EmissiveDraw draw{};
        uint32_t frame = 0, changed = 0;
        bool ambiguous = false;
    };

    struct Connection
    {
        static constexpr uint32_t StartupMeshBatchStep = 32;

        float lastEyePos[3]{};
        bool hasLastEyePos = false;
        uint32_t burstFrames = 0;

        struct MeshCost
        {
            uint32_t bytes = Protocol::BlasAlignment;
            uint32_t lastPoseFrame = 0;
            uint64_t lastSeen = 0;
            uint64_t admitted = 0; // zero means never admitted or rejected by the helper
        };
        struct TextureSlot
        {
            uint32_t index;
            uint32_t lastUsedSerial;
            size_t bytes;
            std::list<TextureKey>::iterator age;
            uint32_t signature;
            uint32_t dimensions, format;
            bool fullRes = false;
            bool dirty = false;
        };
        struct TextureTier
        {
            std::list<TextureKey> age;
            size_t probe = 0;
            uint32_t lastFull = 0;
            std::unordered_map<TextureKey, TextureSlot, TextureKeyHash> slots;
        };

        HANDLE mapping = nullptr;
        Protocol::Shared* shared = nullptr;
        uint32_t generation = 0;
        uint32_t acknowledged = 0;
        uint32_t sceneEpoch = 0;
        uint32_t newMeshLimit = StartupMeshBatchStep;
        std::shared_ptr<const Snapshot> sent;
        std::vector<uint32_t> dynamicSlots, remappedSlots;
        DxrScene::InstanceIndex motionIndex, poseIndex;
        std::vector<SignBinding> signs;
        std::vector<DisplayBinding> displays;
        std::array<uintptr_t, Protocol::MaxEmissiveDraws> signTextures{};
        std::unordered_map<SignKey, SignSample, SignHash> signSamples;
        uint64_t fastPackets = 0, fullPackets = 0, remapAttempts = 0, remapSuccesses = 0;
        uint64_t fullGeneration = 1;
        struct TextureLookup
        {
            TextureKey key;
            uint32_t dimensions, level, slot;
        };
        static constexpr size_t LookupCount = 4096;
        std::array<TextureLookup, LookupCount> textureLookups{};
        uint64_t lookupHits = 0, lookupRequests = 0;
        uint64_t textureDeltas = 0, deltaBytes = 0;
        struct Refresh { TextureKey key; Protocol::TextureTier level; };
        std::vector<Refresh> refresh;
        bool refreshEffects = false;
        std::array<TextureTier, Protocol::TextureTierCount> textures;
        std::unordered_map<TextureKey, uint64_t, TextureKeyHash> failedTextures;
        size_t textureBytes = 0;
        uint32_t displayUploads = 0, lastDisplayUpload = 0;
        uint64_t nextTextureRetry = 0;
        std::unordered_map<uint64_t, MeshCost> meshCosts;
        std::unordered_map<uint64_t, uint32_t> windowSlots;
        uint64_t nextCacheSweep = 0, nextAudit = 0;
        uint32_t auditSerial = 0, auditSubmitted = 0;
        uint32_t paintFinish = 0;
        bool hidePlayerHead = false;
        RenderScene::PlacementSets placements;
        std::array<uint64_t,Protocol::MaxTextureSlots+1> recycled{};
        bool moreToSend = false;
        bool reported = false;
        bool tried = false;

        void ResetTransfers()
        {
            auditSubmitted = 0;
            nextAudit = 0;
            newMeshLimit = StartupMeshBatchStep;
            sent.reset();
            dynamicSlots.clear();
            signs.clear();
            displays.clear();
            signTextures.fill(0);
            windowSlots.clear();
            signSamples.clear();
            fullGeneration = 1;
            placements = {};
            recycled.fill(0);
            refresh.clear();
            refreshEffects = false;
            TargetReads::Reset();
            TextureWrites::Reset();
            for (auto& tier : textures) tier = {};
            failedTextures.clear();
            textureBytes = 0;
            displayUploads = lastDisplayUpload = 0;
            nextTextureRetry = 0;
            meshCosts.clear();
            nextCacheSweep = 0;
            moreToSend = false;
        }

        ~Connection()
        {
            Close();
        }

        void Close()
        {
            if (shared)
                UnmapViewOfFile(shared);
            if (mapping)
                CloseHandle(mapping);
            shared = nullptr;
            mapping = nullptr;
            tried = false;
        }

        bool Open()
        {
            if (tried)
                return shared != nullptr;
            tried = true;
            wchar_t name[96];
            Protocol::MappingName(name, GetCurrentProcessId());
            mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(sizeof(Protocol::Shared)), name);
            if (mapping)
                shared = static_cast<Protocol::Shared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Protocol::Shared)));
            if (!shared)
                FusionLog::Write("RayTracing", "Link", "Could not map the scene for the helper (error %lu)\n", GetLastError());
            return shared != nullptr;
        }
    } link;

    bool Copy(void* out, uintptr_t address, size_t bytes)
    {
        if (address < 0x10000 || bytes > UINTPTR_MAX - address)
            return false;
        __try
        {
            std::memcpy(out, reinterpret_cast<const void*>(address), bytes);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    template <class T>
    T Read(uintptr_t address)
    {
        T value{};
        return Copy(&value, address, sizeof(value)) ? value : T{};
    }

    uint16_t FloatToHalf(float value)
    {
        if (!std::isfinite(value))
            return 0;
        const uint32_t bits = std::bit_cast<uint32_t>(value);
        const uint32_t sign = (bits >> 16) & 0x8000u;
        int32_t exp = int32_t((bits >> 23) & 0xffu) - 127 + 15;
        uint32_t mant = bits & 0x7fffffu;
        if (exp <= 0)
        {
            if (exp < -10)
                return static_cast<uint16_t>(sign);
            mant |= 0x800000u;
            const uint32_t shift = static_cast<uint32_t>(14 - exp);
            return static_cast<uint16_t>(sign | (mant >> shift));
        }
        if (exp >= 31)
            return static_cast<uint16_t>(sign | 0x7bffu);
        return static_cast<uint16_t>(sign | (uint32_t(exp) << 10) | (mant >> 13));
    }

    uint32_t PackHalf2(float u, float v)
    {
        return uint32_t(FloatToHalf(u)) | (uint32_t(FloatToHalf(v)) << 16);
    }

    constexpr uint32_t FmtDxt1 = 0x31545844u; // 'DXT1'
    constexpr uint32_t FmtDxt3 = 0x33545844u; // 'DXT3'
    constexpr uint32_t FmtDxt5 = 0x35545844u; // 'DXT5'
    constexpr uint32_t FmtA8R8G8B8 = 21u;
    constexpr uint32_t FmtX8R8G8B8 = 22u;

    bool IsSupportedTexFormat(uint32_t format)
    {
        return format == FmtDxt1 || format == FmtDxt3 || format == FmtDxt5 ||
            format == FmtA8R8G8B8 || format == FmtX8R8G8B8;
    }

    struct TextureHeader
    {
        uint32_t d3d;
        uint16_t width, height;
        uint32_t format;

        bool Valid() const
        {
            return width >= 4 && height >= 4 && width <= 4096 && height <= 4096 && IsSupportedTexFormat(format);
        }
    };
    static_assert(sizeof(TextureHeader) == 12);

    bool LooksLikeGrcTexturePC(uintptr_t texPtr)
    {
        return texPtr >= 0x10000 && Read<TextureHeader>(texPtr + 0x18).Valid();
    }

    // grmShaderFx texture parameters usually point to grcTextureReference (whose +0x18 is grcTexturePC* m_pTexture),
    // or directly to grcTexturePC. Resolve both.
    uintptr_t ResolveGrcTexture(uintptr_t texPtr)
    {
        if (LooksLikeGrcTexturePC(texPtr))
            return texPtr;
        const auto ref = Read<uintptr_t>(texPtr + 0x18);
        if (LooksLikeGrcTexturePC(ref))
            return ref;
        return 0;
    }

    bool ScriptTextureName(uintptr_t name)
    {
        char text[sizeof("script_rt")]{};
        return Copy(text,name,sizeof(text)) && !text[sizeof(text)-1] && !_stricmp(text,"script_rt");
    }

    // CE links script_rt through a grcTextureReference to grcRenderTargetPC.
    // Its +0x18 is not a D3D texture. Validate the reference and the current
    // target independently so a recycled material cannot redirect a read.
    TextureHeader DisplayHeader(uintptr_t parameter)
    {
        const auto target = GtaIV::ScriptDisplay::Resolve(uint32_t(parameter),Read<uint32_t>,ScriptTextureName);
        if (!target.d3d) return {};
        return {target.d3d,target.width,target.height,FmtA8R8G8B8};
    }

    void DecodeRgb565(uint16_t c, uint8_t out[3])
    {
        const uint32_t r = (c >> 11) & 31u;
        const uint32_t g = (c >> 5) & 63u;
        const uint32_t b = c & 31u;
        out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
        out[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
        out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
    }

    void DecodeDxtColorBlock(const uint8_t* block, uint8_t rgba[16][4], bool allowTransparent)
    {
        const uint16_t c0 = uint16_t(block[0]) | (uint16_t(block[1]) << 8);
        const uint16_t c1 = uint16_t(block[2]) | (uint16_t(block[3]) << 8);
        uint8_t pal[4][4]{};
        DecodeRgb565(c0, pal[0]); pal[0][3] = 255;
        DecodeRgb565(c1, pal[1]); pal[1][3] = 255;
        if (!allowTransparent || c0 > c1)
        {
            for (int c = 0; c < 3; ++c)
            {
                pal[2][c] = static_cast<uint8_t>((2 * int(pal[0][c]) + int(pal[1][c]) + 1) / 3);
                pal[3][c] = static_cast<uint8_t>((int(pal[0][c]) + 2 * int(pal[1][c]) + 1) / 3);
            }
            pal[2][3] = 255;
            pal[3][3] = 255;
        }
        else
        {
            for (int c = 0; c < 3; ++c)
                pal[2][c] = static_cast<uint8_t>((int(pal[0][c]) + int(pal[1][c])) / 2);
            pal[2][3] = 255;
            pal[3][3] = 0;
        }
        const uint32_t bits = uint32_t(block[4]) | (uint32_t(block[5]) << 8) |
            (uint32_t(block[6]) << 16) | (uint32_t(block[7]) << 24);
        for (int i = 0; i < 16; ++i)
        {
            const uint32_t idx = (bits >> (i * 2)) & 3u;
            std::memcpy(rgba[i], pal[idx], 4);
        }
    }

    uint8_t DecodeDxt3Alpha(const uint8_t* alphaBlock, uint32_t pixelIndex)
    {
        const uint8_t a4 = (alphaBlock[pixelIndex >> 1] >> ((pixelIndex & 1u) * 4u)) & 0xFu;
        return static_cast<uint8_t>((a4 << 4) | a4);
    }

    uint8_t DecodeDxt5Alpha(const uint8_t* alphaBlock, uint32_t pixelIndex)
    {
        const uint32_t a0 = alphaBlock[0];
        const uint32_t a1 = alphaBlock[1];
        uint8_t pal[8];
        pal[0] = static_cast<uint8_t>(a0);
        pal[1] = static_cast<uint8_t>(a1);
        if (a0 > a1)
        {
            for (uint32_t i = 1; i <= 6; ++i)
                pal[1 + i] = static_cast<uint8_t>(((7u - i) * a0 + i * a1 + 3u) / 7u);
        }
        else
        {
            for (uint32_t i = 1; i <= 4; ++i)
                pal[1 + i] = static_cast<uint8_t>(((5u - i) * a0 + i * a1 + 2u) / 5u);
            pal[6] = 0;
            pal[7] = 255;
        }
        uint64_t bits = 0;
        for (int i = 0; i < 6; ++i)
            bits |= uint64_t(alphaBlock[2 + i]) << (i * 8);
        const uint32_t code = static_cast<uint32_t>((bits >> (pixelIndex * 3u)) & 7u);
        return pal[code];
    }

    bool DecodeRawPixels(const uint8_t* src, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format,
        uint32_t outW, uint32_t outH, uint8_t* dstRgba, bool lens)
    {
        const bool isDxt1 = format == FmtDxt1;
        const bool isDxt35 = format == FmtDxt3 || format == FmtDxt5;
        if (isDxt1 || isDxt35)
        {
            const uint32_t blockBytes = isDxt1 ? 8u : 16u;
            const uint32_t colorOffset = isDxt1 ? 0u : 8u;
            // Native lens atlases typically shrink from 256 to 128 or 64.
            // These integral footprints never cross a compressed block.
            const uint32_t side = lens && width == outW * 2 && height == outH * 2 ? 2u :
                lens && width == outW * 4 && height == outH * 4 ? 4u : 1u;
            // Group destination samples by source block, including non-integral reductions.
            for (uint32_t y = 0; y < outH;)
            {
                const uint32_t by = (y * height / outH) / 4;
                const uint32_t endY = (std::min)(outH, ((by + 1) * 4 * outH + height - 1) / height);
                for (uint32_t x = 0; x < outW;)
                {
                    const uint32_t bx = (x * width / outW) / 4;
                    const uint32_t endX = (std::min)(outW, ((bx + 1) * 4 * outW + width - 1) / width);
                    const uintptr_t address = reinterpret_cast<uintptr_t>(src) + size_t(by) * pitch + size_t(bx) * blockBytes;
                    uint8_t block[16], texels[16][4];
                    if (!Copy(block, address, blockBytes))
                        return false;
                    DecodeDxtColorBlock(block + colorOffset, texels, isDxt1);
                    for (auto v = y; v < endY; ++v)
                        for (auto u = x; u < endX; ++u)
                        {
                            const auto i = ((v * height / outH) & 3u) * 4u + ((u * width / outW) & 3u);
                            if (side > 1)
                            {
                                // Filter covered colour so a thin signal survives
                                // reduction without pulling RGB from transparent texels.
                                uint32_t sum[4]{};
                                for (uint32_t dy = 0; dy < side; ++dy)
                                    for (uint32_t dx = 0; dx < side; ++dx)
                                    {
                                        const auto j = i + dy * 4 + dx;
                                        const uint32_t alpha = isDxt1 ? texels[j][3] : format == FmtDxt3 ?
                                            DecodeDxt3Alpha(block, j) : DecodeDxt5Alpha(block, j);
                                        for (int c = 0; c < 3; ++c) sum[c] += alpha * texels[j][c];
                                        sum[3] += alpha;
                                    }
                                auto* dst = dstRgba + (size_t(v) * outW + u) * 4;
                                for (int c = 0; c < 3; ++c)
                                    dst[c] = uint8_t(sum[3] ? (sum[c] + sum[3] / 2) / sum[3] : 0);
                                dst[3] = uint8_t((sum[3] + side * side / 2) / (side * side));
                                continue;
                            }
                            if (isDxt35)
                                texels[i][3] = format == FmtDxt3 ? DecodeDxt3Alpha(block, i) : DecodeDxt5Alpha(block, i);
                            std::memcpy(dstRgba + (size_t(v) * outW + u) * 4, texels[i], 4);
                        }
                    x = endX;
                }
                y = endY;
            }
            return true;
        }
        for (uint32_t y = 0; y < outH; ++y)
        {
            const uint32_t sy = (y * height) / outH;
            for (uint32_t x = 0; x < outW; ++x)
            {
                const uint32_t sx = (x * width) / outW;
                uint8_t bgra[4];
                const uintptr_t addr = reinterpret_cast<uintptr_t>(src) + size_t(sy) * pitch + size_t(sx) * 4;
                if (!Copy(bgra, addr, 4))
                    return false;
                auto* dst = &dstRgba[(size_t(y) * outW + x) * 4];
                dst[0] = bgra[2];
                dst[1] = bgra[1];
                dst[2] = bgra[0];
                dst[3] = format == FmtA8R8G8B8 ? bgra[3] : 255;
            }
        }
        return true;
    }

#include "dxrtargetreads.inl"

    bool TryDecodeD3DTexture(IDirect3DTexture9* d3dTex, uint32_t width, uint32_t height, uint32_t format,
        uint32_t outW, uint32_t outH, uint8_t* dstRgba, bool lens, uint64_t now, bool& deferred, bool display)
    {
        if (!d3dTex)
            return false;
        __try
        {
            D3DSURFACE_DESC desc{};
            if (d3dTex->GetType() != D3DRTYPE_TEXTURE || FAILED(d3dTex->GetLevelDesc(0, &desc)))
                return false;
            if (desc.Pool != D3DPOOL_MANAGED && desc.Pool != D3DPOOL_SYSTEMMEM)
            {
                // Support dynamic in-world render targets (e.g. TV screens, computer monitors)
                // via GPU->systemmem readback for modest sizes.
                if (desc.Pool == D3DPOOL_DEFAULT && (desc.Usage & D3DUSAGE_RENDERTARGET) &&
                    (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8) &&
                    desc.Width == width && desc.Height == height && width <= 512 && height <= 512)
                {
                    const auto status = TargetReads::Read(d3dTex,desc,outW,outH,dstRgba,lens,now,display);
                    if (status == TargetReads::Result::Ready) return true;
                    if (status == TargetReads::Result::Pending)
                    {
                        deferred = true;
                        return false;
                    }
                    // A video must never stall the render thread on a synchronous copy.
                    if (display) return false;
                    // Older device implementations can reject lockable targets.
                    ++TargetReads::fallback;
                    IDirect3DDevice9* dev = nullptr;
                    IDirect3DSurface9* srcSurf = nullptr;
                    IDirect3DSurface9* sysSurf = nullptr;
                    bool ok = false;
                    if (SUCCEEDED(d3dTex->GetDevice(&dev)) && dev &&
                        SUCCEEDED(d3dTex->GetSurfaceLevel(0, &srcSurf)) && srcSurf &&
                        SUCCEEDED(dev->CreateOffscreenPlainSurface(width, height, desc.Format, D3DPOOL_SYSTEMMEM, &sysSurf, nullptr)) && sysSurf &&
                        SUCCEEDED(dev->GetRenderTargetData(srcSurf, sysSurf)))
                    {
                        D3DLOCKED_RECT lr{};
                        if (SUCCEEDED(sysSurf->LockRect(&lr, nullptr, D3DLOCK_READONLY)))
                        {
                            ok = lr.pBits && lr.Pitch > 0 && DecodeRawPixels(static_cast<const uint8_t*>(lr.pBits),
                                static_cast<uint32_t>(lr.Pitch), width, height, static_cast<uint32_t>(desc.Format), outW, outH, dstRgba, lens);
                            sysSurf->UnlockRect();
                        }
                    }
                    if (sysSurf) sysSurf->Release();
                    if (srcSurf) srcSurf->Release();
                    if (dev) dev->Release();
                    return ok;
                }
                return false;
            }
            if (display || desc.Width != width || desc.Height != height || desc.Format != static_cast<D3DFORMAT>(format))
                return false;
            TextureWrites::ObserveLocks(d3dTex);
            // Use the game's filtered mip instead of decimating level zero. Lens atlases
            // need the original alpha for the coverage-preserving reduction below.
            UINT level = 0;
            if (!lens && (width > outW || height > outH))
            {
                const UINT levels = d3dTex->GetLevelCount();
                while (level + 1 < levels && level < 12 &&
                    (width >> (level + 1)) >= outW && (height >> (level + 1)) >= outH)
                    ++level;
            }
            for (;;)
            {
                D3DLOCKED_RECT lr{};
                if (SUCCEEDED(d3dTex->LockRect(level, &lr, nullptr, D3DLOCK_READONLY)))
                {
                    const bool ok = lr.pBits && lr.Pitch > 0 && DecodeRawPixels(static_cast<const uint8_t*>(lr.pBits),
                        static_cast<uint32_t>(lr.Pitch), width >> level, height >> level, format, outW, outH, dstRgba, lens);
                    d3dTex->UnlockRect(level);
                    return ok;
                }
                if (!level) return false;
                level = 0;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    // A stream-in can reuse the resource and pixel addresses. Sample the CPU
    // backing only, never lock a GPU texture just to test for changes.
    bool TryCopyCompressedD3DMips(IDirect3DTexture9* d3dTex, uint32_t width, uint32_t height, uint32_t format,
        uint8_t* dst, size_t maxBytes, uint32_t& outMips, size_t& outBytes)
    {
        if (!d3dTex) return false;
        const uint32_t blockBytes = format == FmtDxt1 ? 8u : 16u;
        __try
        {
            D3DSURFACE_DESC desc{};
            if (d3dTex->GetType() != D3DRTYPE_TEXTURE || FAILED(d3dTex->GetLevelDesc(0, &desc))) return false;
            if (desc.Pool != D3DPOOL_MANAGED && desc.Pool != D3DPOOL_SYSTEMMEM) return false;
            if (desc.Width != width || desc.Height != height || desc.Format != static_cast<D3DFORMAT>(format)) return false;
            TextureWrites::ObserveLocks(d3dTex);
            const UINT totalLevels = d3dTex->GetLevelCount();
            const UINT maxMips = (std::min)(totalLevels, 12u);
            size_t written = 0;
            uint32_t copiedMips = 0;
            uint32_t mw = width, mh = height;
            for (UINT lvl = 0; lvl < maxMips; ++lvl)
            {
                const uint32_t rowBytes = ((mw + 3u) / 4u) * blockBytes;
                const uint32_t rows = (mh + 3u) / 4u;
                const size_t mipBytes = size_t(rowBytes) * rows;
                if (written + mipBytes > maxBytes)
                    break;
                D3DLOCKED_RECT lr{};
                if (FAILED(d3dTex->LockRect(lvl, &lr, nullptr, D3DLOCK_READONLY))) break;
                if (!lr.pBits || lr.Pitch < int(rowBytes))
                {
                    d3dTex->UnlockRect(lvl);
                    break;
                }
                const auto* src = static_cast<const uint8_t*>(lr.pBits);
                for (uint32_t r = 0; r < rows; ++r)
                    std::memcpy(dst + written + size_t(r) * rowBytes, src + size_t(r) * lr.Pitch, rowBytes);
                d3dTex->UnlockRect(lvl);
                written += mipBytes;
                ++copiedMips;
                if (mw == 1u && mh == 1u) break;
                mw = mw > 1u ? (mw >> 1u) : 1u;
                mh = mh > 1u ? (mh >> 1u) : 1u;
            }
            if (!copiedMips) return false;
            outMips = copiedMips;
            outBytes = written;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    uint32_t SafeGetD3DFormat(IDirect3DTexture9* d3dTex)
    {
        if (!d3dTex) return 0;
        __try
        {
            D3DSURFACE_DESC desc{};
            if (d3dTex->GetType() == D3DRTYPE_TEXTURE && SUCCEEDED(d3dTex->GetLevelDesc(0, &desc)))
                return static_cast<uint32_t>(desc.Format);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return 0;
    }

    uint32_t Signature(const TextureKey& key)
    {
        if (key.display || !key.texture) return static_cast<uint32_t>(key.d3d ^ (uint64_t(key.d3d) >> 32));
        const auto size = Read<uint32_t>(key.texture + 0x1c);
        const auto format = Read<uint32_t>(key.texture + 0x20);
        uint32_t hash = size * 16777619u ^ format;
        const uint32_t w = size & 65535, h = size >> 16;
        if (!key.pixels || !w || !h || w > 16384 || h > 16384) return hash;
        const uint32_t words = (format == FmtDxt1 || format == FmtDxt3 || format == FmtDxt5)
            ? ((w+3)/4)*((h+3)/4)*(format == FmtDxt1 ? 2 : 4) : w*h;
        for (uint32_t i = 0; i < 7; ++i)
            hash = (hash ^ Read<uint32_t>(key.pixels + ((words-1)*i/6)*4)) * 16777619u;
        return hash;
    }

    void ConsumeTextureWrites(uint64_t now)
    {
        // Video should advance between ordinary 100 ms texture sweeps. Look
        // up only active display slots and retain the previous completed frame
        // while the GPU is copying a newer one.
        for (auto& display : link.displays)
        {
            // The opaque depth surface changes membership only on damage
            // or restoration. Video updates alone stay on the delta path.
            if (display.visibility.Hidden() != display.publishedHidden)
                link.moreToSend = true;
            const auto revision = TextureWrites::Revision(display.key.texture);
            if (display.revision == revision) continue;
            display.revision = revision;
            const auto& sign = link.signs[display.row];
            constexpr auto level = Protocol::TextureTier::Close;
            auto& tier = link.textures[uint32_t(level)];
            const TextureKey key{sign.parameter,sign.key.texture,0,false,true};
            const auto it = tier.slots.find(key);
            if (it == tier.slots.end() || it->second.lastUsedSerial != tier.lastFull || it->second.dirty) continue;
            it->second.dirty = true;
            link.refresh.push_back({key,level});
        }
        static std::unordered_set<uintptr_t> changed;
        if (!TextureWrites::Drain(now,changed)) return;
        for (auto& tier : link.textures)
            for (auto& [key,slot] : tier.slots)
            {
                if (!changed.contains(key.d3d)) continue;
                if (!key.texture) link.refreshEffects = true;
                else if (!slot.dirty && slot.lastUsedSerial == tier.lastFull)
                    link.refresh.push_back({key,RenderScene::TierForSlot(slot.index)});
                slot.dirty = true;
            }
    }

    bool TextureChanged(Connection::TextureTier& tier)
    {
        if (tier.slots.empty()) return false;
        for (size_t i = 0; i < 16; ++i)
        {
            const size_t bucket = tier.probe++ % tier.slots.bucket_count();
            for (auto it = tier.slots.begin(bucket); it != tier.slots.end(bucket); ++it)
            {
                const auto& key = it->first;
                if (!key.texture || it->second.lastUsedSerial != tier.lastFull) continue;
                if (key.display)
                {
                    if (DisplayHeader(key.texture).d3d!=key.d3d) return true;
                    continue;
                }
                if (Read<uintptr_t>(key.texture + 0x48) != key.pixels || Read<uintptr_t>(key.texture + 0x18) != key.d3d)
                    return true;
                if (!link.failedTextures.contains(key) && Signature(key) != it->second.signature) return true;
            }
        }
        return false;
    }

    struct TextureDecodeBudget
    {
        // Slots touched in this packet cannot be recycled until the next one.
        std::bitset<Connection::LookupCount> valid{};
        // Several materials and tiers can request the same device image.
        // Allocate only on frames with outstanding render-target reads.
        std::vector<uintptr_t> pendingTargets;
        bool reuse = false;
        uint32_t regular = 20; // frame-paced streaming budget to prevent CreateCommittedResource hitches
        uint32_t close = 12;
        bool largeDecoded = false;
    };

    uint32_t PublishTextureTier(const TextureKey& key, uint32_t width, uint32_t height, Protocol::TextureTier level,
        uint32_t serial, uint64_t now, TextureDecodeBudget& budget, size_t& bytes, bool refreshOnly = false)
    {
        auto& tier = link.textures[uint32_t(level)];
        const uint32_t maxSlots = Protocol::TextureSlots(blasBudgetMiB.load(std::memory_order_relaxed), level);
        const uint32_t maxSide = Protocol::TextureSide(level);

        auto recycle = tier.slots.end();
        if (const auto found = tier.slots.find(key); found != tier.slots.end())
        {
            auto& slot = found->second;
            if (!refreshOnly)
            {
                if (slot.lastUsedSerial == serial) return slot.index;
                slot.lastUsedSerial = serial;
                tier.age.splice(tier.age.end(), tier.age, slot.age);
                if (!slot.dirty && Signature(key) == slot.signature) return slot.index;
            }
            else if (!slot.dirty) return slot.index;
            recycle = found;
        }
        else if (refreshOnly) return 0;
        else if (tier.slots.size() == maxSlots)
        {
            recycle = tier.slots.find(tier.age.front());
            // Every slot is already referenced by an earlier instance in this snapshot.
            if (recycle->second.lastUsedSerial == serial)
                return 0;
        }

        const bool updating = recycle != tier.slots.end() && recycle->first == key;
        const uint32_t previousSlot = updating ? recycle->second.index : 0u;
        const auto scheduleRetry = [](uint64_t at)
        {
            if (!link.nextTextureRetry || link.nextTextureRetry > at)
                link.nextTextureRetry = at;
        };
        if (const auto failed = link.failedTextures.find(key); failed != link.failedTextures.end())
        {
            if (failed->second > now)
            {
                scheduleRetry(failed->second);
                return previousSlot;
            }
            link.failedTextures.erase(failed);
        }

        uint32_t format = key.display ? FmtA8R8G8B8 : key.texture ? Read<uint32_t>(key.texture + 0x20) : 0u;
        if (!format && key.d3d)
            format = SafeGetD3DFormat(reinterpret_cast<IDirect3DTexture9*>(key.d3d));
        if (!format) return previousSlot;

        // A refresh never removes a slot or changes full-packet membership.
        // In particular, keep the age iterator and write observer alive.
        const auto commit = [&](size_t size, bool fullRes) {
            const uint32_t dimensions = width | (height << 16);
            if (updating)
            {
                auto& slot = recycle->second;
                if (!slot.dirty) link.shared->Frame.Flags |= Protocol::ReflectionFlags::ResetCache;
                link.textureBytes -= slot.bytes;
                link.textureBytes += size;
                slot.bytes = size;
                slot.signature = Signature(key);
                slot.dimensions = dimensions;
                slot.format = format;
                slot.fullRes = fullRes;
                slot.dirty = false;
                return slot.index;
            }
            uint32_t index = Protocol::TextureBase(level) + static_cast<uint32_t>(tier.slots.size()) + 1u;
            if (recycle != tier.slots.end())
            {
                index = recycle->second.index;
                link.recycled[index] = link.fullGeneration+1;
                link.textureBytes -= recycle->second.bytes;
                TextureWrites::Forget(recycle->first.d3d);
                tier.age.erase(recycle->second.age);
                tier.slots.erase(recycle);
            }
            const auto age = tier.age.insert(tier.age.end(),key);
            tier.slots.emplace(key,Connection::TextureSlot{index,serial,size,age,Signature(key),dimensions,format,fullRes});
            TextureWrites::Watch(key.d3d);
            link.textureBytes += size;
            return index;
        };

        // Native compressed BC1/BC2/BC3 bindless fast-path for all 4 tiers (up to 2048px Close/Detailed, 1024px Standard/Fallback).
        const uint32_t maxBcDim = (level == Protocol::TextureTier::Close || level == Protocol::TextureTier::Detailed) ? 2048u : 1024u;
        const bool canBindlessBc = !key.lens && key.d3d &&
            (format == FmtDxt1 || format == FmtDxt3 || format == FmtDxt5) &&
            width >= 32u && height >= 32u && width <= maxBcDim && height <= maxBcDim &&
            (width & 3u) == 0u && (height & 3u) == 0u;
        if (canBindlessBc && sizeof(Protocol::TextureRecord) < Protocol::TextureCapacity - bytes)
        {
            auto& bcBudget = level == Protocol::TextureTier::Close ? budget.close : budget.regular;
            if (!bcBudget)
            {
                if (!refreshOnly) link.moreToSend = true;
                return previousSlot;
            }
            const uint32_t bcFlag = format == FmtDxt1 ? Protocol::TextureFlags::Bc1 :
                format == FmtDxt3 ? Protocol::TextureFlags::Bc2 : Protocol::TextureFlags::Bc3;
            auto* dst = link.shared->TextureData + bytes;
            auto* payload = dst + sizeof(Protocol::TextureRecord);
            const size_t avail = Protocol::TextureCapacity - bytes - sizeof(Protocol::TextureRecord);
            uint32_t copiedMips = 0;
            size_t copiedBytes = 0;
            // Defer a promotion instead of caching a truncated mip chain or
            // permanently decimating a large texture to the linear pool size.
            const uint32_t levels = std::bit_width((std::max)(width,height));
            const Protocol::TextureRecord chain{ 1u,width,height,bcFlag | (levels << Protocol::TextureFlags::MipShift) };
            if (Protocol::TexturePayloadBytes(chain) > avail)
            {
                if (!refreshOnly) link.moreToSend = true;
                return previousSlot;
            }
            if (TryCopyCompressedD3DMips(reinterpret_cast<IDirect3DTexture9*>(key.d3d), width, height, format, payload, avail, copiedMips, copiedBytes))
            {
                const uint32_t cost = (std::min)(2u, (std::max)(1u, static_cast<uint32_t>(copiedBytes >> 18)));
                if (cost <= bcBudget)
                {
                    bcBudget -= cost;
                    const auto slot = commit(copiedBytes,true);
                    const Protocol::TextureRecord record{ slot, width, height, bcFlag | (copiedMips << Protocol::TextureFlags::MipShift) };
                    std::memcpy(dst, &record, sizeof(record));
                    bytes += sizeof(Protocol::TextureRecord) + copiedBytes;
                    return slot;
                }
                if (!refreshOnly) link.moreToSend = true;
                return previousSlot;
            }
        }
        const uint32_t outW = (std::min)(width, maxSide);
        const uint32_t outH = (std::min)(height, maxSide);
        const size_t pixelBytes = size_t(outW) * outH * 4;
        const size_t needed = sizeof(Protocol::TextureRecord) + pixelBytes;
        constexpr uint32_t unit = 64 * 64 * 4;
        const uint32_t decodeCost = static_cast<uint32_t>((pixelBytes + unit - 1) / unit);
        auto& remaining = level == Protocol::TextureTier::Close ? budget.close : budget.regular;
        // A 512-square RGBA map costs 64 units, more than even the burst
        // allowance. Admit one oversized close map per packet.
        const bool large = level == Protocol::TextureTier::Close && decodeCost > remaining && !budget.largeDecoded;
        if ((!large && decodeCost > remaining) || needed > Protocol::TextureCapacity - bytes)
        {
            if (!refreshOnly) link.moreToSend = true;
            return previousSlot;
        }
        auto* dst = link.shared->TextureData + bytes;
        auto* rgba = dst + sizeof(Protocol::TextureRecord);
        bool decoded = false, deferred = false;
        // A device write can leave the original CPU backing unchanged.
        const bool deviceOnly = updating && recycle->second.dirty && key.d3d;
        if (!deviceOnly && key.pixels)
        {
            const bool dxt1 = format == FmtDxt1;
            const uint32_t pitch = dxt1 || format == FmtDxt3 || format == FmtDxt5
                ? ((width + 3u) / 4u) * (dxt1 ? 8u : 16u) : uint32_t(width) * 4u;
            decoded = DecodeRawPixels(reinterpret_cast<const uint8_t*>(key.pixels), pitch, width, height, format, outW, outH, rgba, key.lens);
        }
        if (!decoded && key.d3d)
        {
            auto& pending = budget.pendingTargets;
            if (std::ranges::find(pending,key.d3d) != pending.end()) deferred = true;
            else
            {
                decoded = TryDecodeD3DTexture(reinterpret_cast<IDirect3DTexture9*>(key.d3d),
                    width,height,format,outW,outH,rgba,key.lens,now,deferred,key.display);
                if (deferred) pending.push_back(key.d3d);
            }
        }
        if (deferred)
        {
            if (!updating)
            {
                // Initial admission still needs a texture slot and bindings.
                scheduleRetry(now+16);
            }
            else if (!refreshOnly)
            {
                recycle->second.dirty = true;
                link.refresh.push_back({key,level});
            }
            // Refresh-only work stays in the queue until its copy is ready.
            return previousSlot;
        }
        budget.largeDecoded |= large;
        remaining -= (std::min)(remaining,decodeCost);
        if (!decoded)
        {
            // Back off permanent failures. An existing image can become readable
            // again on the next pass, so retry its slot sooner.
            const uint64_t retryAt = now + ((updating || key.display) ? 1000 : 30000);
            link.failedTextures.emplace(key, retryAt);
            scheduleRetry(retryAt);
            return previousSlot;
        }

        const auto slot = commit(pixelBytes,false);
        if (key.display)
        {
            ++link.displayUploads;
            link.lastDisplayUpload = FrameHistory::Frame();
        }
        // The game's G-buffer albedo is used directly by deferred_lighting, so no sRGB decode here.
        const Protocol::TextureRecord record{ slot, outW, outH, 0u };
        std::memcpy(dst, &record, sizeof(record));
        bytes += needed;
        return slot;
    }

    uint32_t PublishTexture(uintptr_t texture, bool preferredDetail, uint32_t serial, uint64_t now, TextureDecodeBudget& budget, size_t& bytes, bool lens = false, bool close = false)
    {
        if (texture < 0x10000) return 0;
        // Read the contiguous grcTexturePC fields once per request. A streamed
        // replacement can change either pointer even at the same game address.
        const auto header = Read<TextureHeader>(texture + 0x18);
        if (!header.Valid()) return 0;
        const uint32_t width = header.width, height = header.height;
        const TextureKey key{ texture, header.d3d, Read<uintptr_t>(texture + 0x48), lens };
        if (!key.d3d && !key.pixels) return 0;

        using Tier = Protocol::TextureTier;
        const auto target = close ? Tier::Close : preferredDetail ? Tier::Detailed : Tier::Standard;
        uint32_t highest = Protocol::TextureTierCount - 1;
        while (highest && (std::max)(width, height) <= Protocol::TextureSide(Tier(highest - 1))) --highest;
        const uint32_t required = (std::min)(highest, uint32_t(target));
        const uint32_t dimensions = width | (height << 16);
        size_t bucket = 0;
        if (budget.reuse)
        {
            ++link.lookupRequests;
            const auto hash = TextureKeyHash{}(key);
            bucket = (hash ^ (hash >> 16)) & (Connection::LookupCount - 1);
            const auto& cached = link.textureLookups[bucket];
            if (budget.valid[bucket] && cached.key == key && cached.dimensions == dimensions && cached.level >= required)
            {
                ++link.lookupHits;
                return cached.slot;
            }
            // A promotion may pin a different slot even if decoding fails.
            budget.valid.reset(bucket);
        }
        // Native bindless BC textures are already full-resolution with full mip chains in any tier:
        // reuse an existing full-res slot immediately instead of re-uploading into Close/Detailed when cars approach.
        for (uint32_t t = Protocol::TextureTierCount; t-- > 0;)
        {
            auto& tier = link.textures[t];
            const auto found = tier.slots.find(key);
            if (found != tier.slots.end() && found->second.fullRes)
            {
                auto& slot = found->second;
                if (slot.lastUsedSerial == serial || (!slot.dirty && Signature(key) == slot.signature))
                {
                    if (slot.lastUsedSerial != serial)
                    {
                        slot.lastUsedSerial = serial;
                        tier.age.splice(tier.age.end(), tier.age, slot.age);
                    }
                    if (budget.reuse)
                    {
                        link.textureLookups[bucket] = { key, dimensions, highest, slot.index };
                        budget.valid.set(bucket);
                    }
                    return slot.index;
                }
            }
        }
        for (uint32_t i = highest + 1; i-- > 0;)
        {
            uint32_t slot = 0;
            if (i > required)
            {
                const auto& slots = link.textures[i].slots;
                if (const auto found = slots.find(key); found != slots.end() && found->second.lastUsedSerial == serial)
                    slot = found->second.index;
            }
            else
                slot = PublishTextureTier(key, width, height, Tier(i), serial, now, budget, bytes);
            if (!slot) continue;
            // Do not cache a fallback after a failed higher-detail request.
            if (budget.reuse && i >= required)
            {
                link.textureLookups[bucket] = {key, dimensions, i, slot};
                budget.valid.set(bucket);
            }
            return slot;
        }
        return 0;
    }

    // The moving dots are a separate additive draw without an entity. Tag only the
    // blank backing, never the entire building or every draw using pixel shader 11B.
    bool TickerBacking(uintptr_t texture)
    {
        char name[96]{};
        if (!texture || !Copy(name, Read<uintptr_t>(texture + 0x14), sizeof(name) - 1)) return false;
        const char* base = name;
        for (const char* c = name; *c; ++c)
            if (*c == '/' || *c == '\\') base = c + 1;
        return !_stricmp(base, "dc_tickertape_off") || !_stricmp(base, "dc_tickertape_off.dds");
    }

    bool EffectNamed(uintptr_t shader, const char* effect, bool allowAlpha);

    void FindMaterialTextures(uintptr_t shader, Mesh& mesh)
    {
        const auto params = Read<uintptr_t>(shader + 0x14);
        const auto count = Read<uint8_t>(shader + 0x1c);
        const auto types = Read<uintptr_t>(shader + 0x24);
        const auto hashes = Read<uintptr_t>(shader + 0x34);
        if (!params || !types || !count || count > 32)
            return;
        for (uint8_t i = 0; i < count; ++i)
        {
            if (Read<uint8_t>(types + i) != 0)
                continue;
            const auto tex = Read<uintptr_t>(params + i * sizeof(uintptr_t));
            if (!tex)
                continue;
            // Lowercase Jenkins hashes use the same parameter order as emissiveMultiplier.
            const auto hash = hashes ? Read<uint32_t>(hashes + size_t(i) * 4) : 0u;
            const auto resolved = ResolveGrcTexture(tex);
            if (!resolved)
            {
                if ((hash==0x2b5170fdu || hash==0xf1fe2b71u) && ScriptTextureName(Read<uintptr_t>(tex+0x14)) &&
                    EffectNamed(shader,"gta_emissivestrong",true))
                {
                    mesh.scriptDisplay = true;
                    mesh.diffuseParameter = params + i * sizeof(uintptr_t);
                    return;
                }
                continue;
            }
            switch (hash)
            {
            // The extended plate has two sets of maps. Never use the
            // glyph atlas itself as the plate's background or normal.
            case 0xdfc38e69u:
                mesh.grcTexture = resolved;
                mesh.diffuseParameter = params + i * sizeof(uintptr_t);
                continue;
            case 0xf09feb7fu:
                mesh.plateLetters = resolved;
                continue;
            case 0x8c5addc7u: mesh.normalTexture = resolved; continue;
            case 0x7ff4975cu: mesh.specTexture = resolved; continue;
            case 0x6c0cc8a8u: continue; // glyph normal
            case 0x7e9a27feu: mesh.dirtTexture = resolved; continue; // DirtSampler
            case 0x05645204u: mesh.liveryTexture = resolved; continue; // TextureSampler2
            case 0xf6543dd6u: mesh.damageTexture = resolved; continue; // damageTextureSampler
            case 0x2b5170fdu: // TextureSampler
            case 0xf1fe2b71u: // DiffuseSampler
                mesh.grcTexture = resolved;
                mesh.diffuseParameter = params + i * sizeof(uintptr_t);
                continue;
            case 0x46b7c64fu: // BumpSampler
            case 0x8ac11cb0u: mesh.normalTexture = resolved; continue; // NormalSampler
            case 0x691b10c8u: // SpecularSampler
            case 0x608799c6u: mesh.specTexture = resolved; continue; // SpecSampler
            }
            char name[64]{};
            const auto namePtr = Read<uintptr_t>(tex + 0x14);
            std::string lower;
            if (namePtr && Copy(name, namePtr, sizeof(name) - 1))
                for (const unsigned char c : std::string(name))
                    lower.push_back(static_cast<char>(std::tolower(c)));
            const auto has = [&](const char* tag) { return lower.find(tag) != std::string::npos; };
            if (has("_norm") || has("normal") || has("bump") || has("_n.") || lower.ends_with("_n"))
            {
                if (!mesh.normalTexture) mesh.normalTexture = resolved;
            }
            else if (has("_spec") || has("_s.") || lower.ends_with("_s"))
            {
                if (!mesh.specTexture) mesh.specTexture = resolved;
            }
            else if (!mesh.grcTexture && !has("envmap") && !has("reflect"))
            {
                mesh.grcTexture = resolved;
                mesh.diffuseParameter = params + i * sizeof(uintptr_t);
            }
            else if (!has("envmap") && !has("reflect") && EffectNamed(shader, "gta_terrain", false))
            {
                if (!mesh.liveryTexture) mesh.liveryTexture = resolved;
                else if (!mesh.dirtTexture) mesh.dirtTexture = resolved;
            }
        }
    }

    struct Placement
    {
        float rows[3][4]{};
    };

    bool ValidPlacement(const Placement& placement)
    {
        for (const auto& row : placement.rows)
            for (float value : row)
                if (!std::isfinite(value))
                    return false;
        const auto& a = placement.rows[0];
        const auto& b = placement.rows[1];
        const auto& c = placement.rows[2];
        const float determinant = a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
        return std::isfinite(determinant) && std::abs(determinant) > 1e-8f;
    }

    // CPlaceable: position +0x10, heading +0x1c, optional matrix pointer +0x20. RAGE stores axes in rows.
    bool GetPlacement(uintptr_t entity, Placement& placement)
    {
        struct { float position[3], heading; uintptr_t matrix; } place{};
        if (!Copy(&place, entity + 0x10, sizeof(place)))
            return false;
        if (place.matrix)
        {
            float matrix[4][4];
            if (!Copy(matrix, place.matrix, sizeof(matrix)))
                return false;
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 4; ++col)
                    placement.rows[row][col] = matrix[col][row];
        }
        else
        {
            const float c = std::cos(place.heading), s = std::sin(place.heading);
            placement = {{{ c, -s, 0, place.position[0] }, { s, c, 0, place.position[1] }, { 0, 0, 1, place.position[2] }}};
        }
        return ValidPlacement(placement);
    }

    struct Model
    {
        uintptr_t info = 0;
        float box[2][4]{};
        uint32_t timeMask = 0;
        bool movingRoot = false;
        bool timed = false;
        bool valid = false;
    };

    struct WorldBox
    {
        float min[3];
        float max[3];

        float DistanceSquared(const float centre[3]) const
        {
            float distance = 0.0f;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float outside = (std::max)(0.f, (std::max)(min[axis] - centre[axis], centre[axis] - max[axis]));
                distance += outside * outside;
            }
            return distance;
        }

        bool Intersects(const PriorityFrustum& frustum) const
        {
            if (!frustum.count)
                return false;
            for (size_t i = 0; i < frustum.count; ++i)
            {
                const auto& plane = frustum.planes[i];
                const float x = plane.normal.x >= 0.0f ? max[0] : min[0];
                const float y = plane.normal.y >= 0.0f ? max[1] : min[1];
                const float z = plane.normal.z >= 0.0f ? max[2] : min[2];
                if (Dot(plane.normal, { x, y, z }) + plane.offset < 0.0f)
                    return false;
            }
            return true;
        }
    };

    struct Candidate
    {
        Placement placement;
        uintptr_t entity;
        uintptr_t parent;
        uint16_t model;
        uint32_t flags;
        float distanceSquared;
        WorldBox bounds;
        float priorityDistanceSquared = 0.0f;
        uint32_t surface = 0;
        bool requiresPose = false;
        int32_t animatedHandle = -1;
    };

    // Conservative bounds of scaled entities and long map sections whose origin is outside the collection radius.
    WorldBox WorldBounds(const Placement& placement, const Model& model)
    {
        WorldBox bounds{};
        for (int row = 0; row < 3; ++row)
        {
            float low = placement.rows[row][3], high = low;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float a = placement.rows[row][axis] * model.box[0][axis];
                const float b = placement.rows[row][axis] * model.box[1][axis];
                low += (std::min)(a, b);
                high += (std::max)(a, b);
            }
            bounds.min[row] = low;
            bounds.max[row] = high;
        }
        return bounds;
    }

    PriorityCamera MakePriorityCamera(const Protocol::FrameData& frame)
    {
        PriorityCamera camera{};
        if (!(frame.Flags & Protocol::ReflectionFlags::Enabled))
            return camera;
        camera.eye = { frame.EyePosition[0], frame.EyePosition[1], frame.EyePosition[2] };
        if (!std::isfinite(Dot(camera.eye, camera.eye)))
            return {};
        camera.independent = Protocol::IndependentCamera(frame.Fx.Debug,currentRasterOptions);
        camera.interior = frame.InteriorFactor >= 0.99f;
        camera.water = frame.Water != 0;
        camera.adaptive = (frame.Flags & Protocol::ReflectionFlags::Adaptive) != 0;
        if (camera.adaptive && !(disabledQuality.load(std::memory_order_relaxed) & 2048u) && std::isfinite(frame.EffectPressure))
            camera.lodPressure = std::clamp(frame.EffectPressure,0.f,1.f);
        camera.storefronts = (frame.Flags & Protocol::ReflectionFlags::Storefronts) != 0;

        const auto& clip = frame.WorldToClip;
        for (int axis = 0; axis < 2; ++axis)
            for (float sign : { -1.0f, 1.0f })
            {
                // A margin keeps nearby objects eligible while they are crossing the edge of the screen.
                constexpr float padding = 1.15f;
                const PriorityPlane plane{
                    { padding * clip[3][0] + sign * clip[axis][0], padding * clip[3][1] + sign * clip[axis][1],
                        padding * clip[3][2] + sign * clip[axis][2] },
                    padding * clip[3][3] + sign * clip[axis][3]
                };
                const float lengthSquared = Dot(plane.normal, plane.normal);
                if (!std::isfinite(plane.offset) || !std::isfinite(lengthSquared) || lengthSquared <= 1e-8f)
                    return {};
                camera.frustum.planes[camera.frustum.count++] = plane;
            }
        return camera;
    }

    std::array<PriorityFrustum, 2> ReflectedPriorityFrusta(const PriorityCamera& camera)
    {
        std::array<PriorityFrustum, 2> reflections{};
        if (!camera.frustum.count || !camera.storefronts)
            return reflections;
        size_t count = 0;
        for (const auto& inst : staticCache.storefronts)
        {
            const auto& indices = inst.mesh->storefrontTriangle;
            const auto a = inst.WorldVertex(indices[0]), b = inst.WorldVertex(indices[1]), c = inst.WorldVertex(indices[2]);
            const auto toEye = camera.eye - (a + b + c) * (1.0f / 3.0f);
            if (Dot(toEye, toEye) > Protocol::StorefrontRange * Protocol::StorefrontRange)
                continue;
            const WorldBox triangle{
                { (std::min)({ a.x, b.x, c.x }), (std::min)({ a.y, b.y, c.y }), (std::min)({ a.z, b.z, c.z }) },
                { (std::max)({ a.x, b.x, c.x }), (std::max)({ a.y, b.y, c.y }), (std::max)({ a.z, b.z, c.z }) }
            };
            if (!triangle.Intersects(camera.frustum))
                continue;
            auto normal = Cross(b - a, c - a);
            const float lengthSquared = Dot(normal, normal);
            if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-8f)
                continue;
            normal = normal * ((Dot(normal, toEye) < 0.0f ? -1.0f : 1.0f) / std::sqrt(lengthSquared));
            const float depth = Dot(normal, a);
            if (count && Dot(reflections[0].planes[4].normal, normal) > 0.995f &&
                std::abs(reflections[0].planes[4].offset + depth) < 0.5f)
                continue;

            // Reflect the camera's frustum in the glass and retain the side of the pane facing the camera.
            auto& reflected = reflections[count++];
            reflected = camera.frustum;
            for (size_t i = 0; i < reflected.count; ++i)
            {
                auto& plane = reflected.planes[i];
                const float alongNormal = 2.0f * Dot(normal, plane.normal);
                plane.normal = plane.normal - normal * alongNormal;
                plane.offset += depth * alongNormal;
            }
            reflected.planes[reflected.count++] = { normal, -depth };
            if (count == reflections.size())
                break;
        }
        return reflections;
    }

    struct MeshSource
    {
        uintptr_t geometry;
        uintptr_t shader;
        uintptr_t vertices;
        uintptr_t indices;
        uint32_t stride;
        uint32_t vertexCount;
        uint32_t indexCount;
        uint16_t model;
        uint16_t positionOffset;
        uint16_t normalOffset;
        uint8_t normalType = D3DDECLTYPE_UNUSED;
        bool captureNormals;
        uint16_t morphOffset;
        uint32_t morphHash;
        bool damageWeights;
        uint16_t colorOffset;
        uint16_t uvOffset, uv1Offset;
        uint8_t uv1Type;
        uint16_t weightOffset;
        uint16_t indexOffset;
        uint16_t boneMapCount;
        uintptr_t boneMap;
        uint8_t uvType; // 0: none, 1: float2, 2: float16_2
        bool hasColor;
        bool vehicleLamp, rgbaColor, packedIndices, packedWeights;
        uint32_t boneMapHash;
        bool hasSkinning, rigidObjectRoot;
        bool cutout;
        bool decal;
        bool storefront;
        bool groundOnly;
        bool emissive;
        bool emissiveNight;
        bool emissiveOnly;
        uint32_t additiveBlend;
        bool trafficSignal;
        uint8_t buildingBone;
        bool hasFragmentTransform;
        std::array<float, 12> fragmentTransform; // row-vector 4x3, child bind pose in model space
        bool operator==(const MeshSource&) const = default;

        size_t Bytes() const
        {
            const size_t vertexBytes = 3 * sizeof(float) + (uvType ? sizeof(uint32_t) : 0) +
                (captureNormals ? sizeof(uint32_t) : 0) +
                (hasSkinning ? sizeof(SkinVertex) : 0) + (damageWeights || uv1Type || ((emissive || decal) && hasColor) ? sizeof(uint32_t) : 0);
            return size_t(vertexCount) * vertexBytes + size_t(indexCount) * sizeof(uint32_t);
        }
    };

    struct MeshSourceHash
    {
        size_t operator()(const MeshSource& m) const
        {
            return (m.geometry >> 4) ^ (m.shader * 2654435761u) ^ (m.vertices * 16777619u) ^ m.indices ^ m.morphHash ^ m.boneMapHash;
        }
    };

    struct CachedMesh
    {
        std::shared_ptr<const Mesh> mesh; // null when the ground filter kept no triangles
        uint64_t lastUsed;
        bool actor = false;
    };
    std::unordered_map<MeshSource, CachedMesh, MeshSourceHash> cache;

    enum class MeshStatus { Ready, Shader, Layout, Buffers, Budget, Invalid };

    MeshStatus GetMeshSource(uintptr_t geometry, uintptr_t shader, MeshSource& mesh, bool allowSkinned, bool object)
    {
        const auto vb = Read<uintptr_t>(geometry + 0xc), ib = Read<uintptr_t>(geometry + 0x1c);
        if (!geometry || !vb || !ib || (!allowSkinned && (Read<uintptr_t>(geometry + 0x44) || Read<uint32_t>(geometry + 0x48))) ||
            Read<uint16_t>(geometry + 0x36) != 3)
            return MeshStatus::Layout;
        mesh.geometry = geometry;
        mesh.shader = shader;
        mesh.vertices = Read<uintptr_t>(vb + 0x20);
        mesh.indices = Read<uintptr_t>(ib + 0x10);
        mesh.stride = Read<uint32_t>(vb + 0xc);
        mesh.vertexCount = Read<uint16_t>(vb + 4);
        mesh.indexCount = Read<uint32_t>(geometry + 0x2c);
        mesh.hasColor = false;
        mesh.colorOffset = 0;
        mesh.uvType = 0;
        mesh.uvOffset = 0;
        mesh.hasSkinning = false;
        mesh.weightOffset = 0;
        mesh.indexOffset = 0;
        mesh.boneMap = 0;
        mesh.boneMapCount = 0;
        if (!mesh.vertices || !mesh.indices || !mesh.vertexCount || !mesh.indexCount || mesh.indexCount % 3 ||
            mesh.indexCount > Read<uint32_t>(ib + 4) || mesh.stride > 256)
            return MeshStatus::Buffers;

        // grmGeometryQB +4 is the first stream's RAGE declaration. CE 0x423610 passes its inline
        // elements (+0xc) to CreateVertexDeclaration on first use. +0x40 is the two-stream variant.
        const auto decl = Read<uintptr_t>(geometry + 4);
        if (!decl)
            return MeshStatus::Layout;
        bool position = false;
        bool hasWeights = false, hasIndices = false;
        for (unsigned i = 0; i <= MAXD3DDECLLENGTH; ++i)
        {
            D3DVERTEXELEMENT9 element;
            if (!Copy(&element, decl + 0xc + i * sizeof(element), sizeof(element)))
                return MeshStatus::Layout;
            if (element.Stream == 0xff)
            {
                if (mesh.rigidObjectRoot && (!hasWeights || !hasIndices)) return MeshStatus::Layout;
                if ((allowSkinned || mesh.rigidObjectRoot) && hasIndices)
                {
                    mesh.hasSkinning = true;
                    if (!hasWeights) mesh.weightOffset = UINT16_MAX;
                    mesh.boneMap = Read<uintptr_t>(geometry + 0x38);
                    mesh.boneMapCount = Read<uint16_t>(geometry + 0x3e);
                }
                return position ? MeshStatus::Ready : MeshStatus::Layout;
            }
            if (element.Stream != 0)
                return MeshStatus::Layout;
            if (!allowSkinned && (element.Usage == D3DDECLUSAGE_BLENDINDICES || element.Usage == D3DDECLUSAGE_BLENDWEIGHT))
            {
                if (!object || element.UsageIndex || (element.Usage == D3DDECLUSAGE_BLENDINDICES ? hasIndices : hasWeights))
                    return MeshStatus::Layout;
                mesh.rigidObjectRoot = true;
            }
            if (element.Usage == D3DDECLUSAGE_POSITION && !element.UsageIndex &&
                (element.Type == D3DDECLTYPE_FLOAT3 || element.Type == D3DDECLTYPE_FLOAT4) && element.Offset + 12u <= mesh.stride)
            {
                position = true;
                mesh.positionOffset = element.Offset;
            }
            else if (element.Usage == D3DDECLUSAGE_BLENDWEIGHT && !element.UsageIndex &&
                (element.Type == D3DDECLTYPE_D3DCOLOR || element.Type == D3DDECLTYPE_UBYTE4N) && element.Offset + 4u <= mesh.stride)
            {
                hasWeights = true;
                mesh.packedWeights = element.Type == D3DDECLTYPE_D3DCOLOR;
                mesh.weightOffset = element.Offset;
            }
            else if (element.Usage == D3DDECLUSAGE_BLENDINDICES && !element.UsageIndex &&
                (element.Type == D3DDECLTYPE_D3DCOLOR || element.Type == D3DDECLTYPE_UBYTE4 ||
                 element.Type == D3DDECLTYPE_UBYTE4N) && element.Offset + 4u <= mesh.stride)
            {
                hasIndices = true;
                mesh.packedIndices = element.Type == D3DDECLTYPE_D3DCOLOR;
                mesh.indexOffset = element.Offset;
            }
            else if (element.Usage == D3DDECLUSAGE_NORMAL && !element.UsageIndex)
            {
                mesh.normalType = element.Type;
                mesh.normalOffset = element.Offset;
                const unsigned width = element.Type == D3DDECLTYPE_FLOAT3 || element.Type == D3DDECLTYPE_FLOAT4 ? 12u :
                    element.Type == D3DDECLTYPE_SHORT4N ? 8u :
                    element.Type == D3DDECLTYPE_DEC3N || element.Type == D3DDECLTYPE_UBYTE4N ? 4u : 0u;
                mesh.captureNormals = width && element.Offset + width <= mesh.stride;
            }
            else if (element.Usage == D3DDECLUSAGE_COLOR && !element.UsageIndex &&
                (element.Type == D3DDECLTYPE_D3DCOLOR || (mesh.vehicleLamp && element.Type == D3DDECLTYPE_UBYTE4N)) &&
                element.Offset + 4u <= mesh.stride)
            {
                mesh.hasColor = true;
                mesh.rgbaColor = element.Type == D3DDECLTYPE_UBYTE4N;
                mesh.colorOffset = element.Offset;
            }
            else if (allowSkinned && element.Usage == D3DDECLUSAGE_POSITION && element.UsageIndex == 1 &&
                (element.Type == D3DDECLTYPE_FLOAT3 || element.Type == D3DDECLTYPE_FLOAT4) && element.Offset + 12u <= mesh.stride)
                mesh.morphOffset = element.Offset;
            else if (element.Usage == D3DDECLUSAGE_TEXCOORD && element.UsageIndex == 1 && allowSkinned)
            {
                if (element.Type == D3DDECLTYPE_FLOAT2 && element.Offset + 8u <= mesh.stride) mesh.uv1Type = 1;
                if (element.Type == D3DDECLTYPE_FLOAT16_2 && element.Offset + 4u <= mesh.stride) mesh.uv1Type = 2;
                mesh.uv1Offset = element.Offset;
            }
            else if (element.Usage == D3DDECLUSAGE_TEXCOORD && !element.UsageIndex)
            {
                if (element.Type == D3DDECLTYPE_FLOAT2 && element.Offset + 8u <= mesh.stride)
                {
                    mesh.uvType = 1;
                    mesh.uvOffset = element.Offset;
                }
                else if (element.Type == D3DDECLTYPE_FLOAT16_2 && element.Offset + 4u <= mesh.stride)
                {
                    mesh.uvType = 2;
                    mesh.uvOffset = element.Offset;
                }
            }
        }
        return MeshStatus::Layout;
    }

    bool LayerPreset(uintptr_t shader)
    {
        return EffectNamed(shader,"gta_decal",true) || EffectNamed(shader,"gta_decal_dirt",true) ||
            EffectNamed(shader,"gta_decal_glue",true) || EffectNamed(shader,"gta_normal_decal",true) ||
            EffectNamed(shader,"gta_spec_decal",true) || EffectNamed(shader,"gta_normal_spec_decal",true);
    }

    uint32_t ReadDirtDecalMask(uintptr_t shader)
    {
        // The deferred pass uses dot(TextureSampler.rgb, dirtDecalMask)
        // for coverage. A missing parameter must never expose the atlas.
        const auto hashes = Read<uintptr_t>(shader + 0x34);
        const auto params = Read<uintptr_t>(shader + 0x14);
        const auto types = Read<uintptr_t>(shader + 0x24);
        const auto count = Read<uint8_t>(shader + 0x1c);
        for (unsigned j = 0; hashes && params && types && j < count && j < 32; ++j)
        {
            if (Read<uint32_t>(hashes + j*4) != 0x3e95fa90u || !Read<uint8_t>(types + j)) continue;
            float mask[3];
            if (Copy(mask,Read<uintptr_t>(params + j*4),sizeof(mask)) &&
                std::ranges::all_of(mask,[](float v){ return std::isfinite(v) && v >= 0.f; }))
                return Protocol::PackLayerMask(mask[0],mask[1],mask[2]);
            break;
        }
        return 0;
    }

    bool AlphaPreset(uintptr_t shader)
    {
        return EffectNamed(shader,"gta_alpha",false) || EffectNamed(shader,"gta_normal_alpha",false) ||
            EffectNamed(shader,"gta_spec_alpha",false) || EffectNamed(shader,"gta_normal_spec_alpha",false);
    }

    struct TextureRule { uint32_t family = 0, flags = 0, pbr = 0, slice = 0; };
    std::unordered_map<std::string, TextureRule> materialRules;

    std::string MaterialName(std::string name)
    {
        for (auto& ch : name) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        if (name.starts_with("pack:/")) name.erase(0, 6);
        if (name.ends_with(".dds")) name.resize(name.size() - 4);
        return name;
    }

    int atlasMode = 0;

    bool AtlasShader(uintptr_t shader)
    {
        // Decals can share the base effect with opaque materials. Prefer
        // the actual preset, falling back only when the preset is absent.
        for (const uintptr_t offset : { 0x48u, 0x44u })
        {
            char name[64]{};
            const auto address = Read<uintptr_t>(shader + offset);
            if (!address) continue;
            if (!Copy(name, address, sizeof(name) - 1)) return false;
            if (!*name) continue;
            const auto length = std::strlen(name);
            if (length >= 4 && (!_stricmp(name + length - 4, ".sps") || !_stricmp(name + length - 4, ".fxc")))
                name[length - 4] = 0;
            return !_stricmp(name, "gta_default") || !_stricmp(name, "gta_spec") ||
                !_stricmp(name, "gta_normal") || !_stricmp(name, "gta_normal_spec");
        }
        return false;
    }

    // Exact INI rules always win. Use conservative names from map drawables,
    // never "road" alone (drains, traffic signs and markings use it too).
    TextureRule MaterialRule(uintptr_t texture, uintptr_t shader)
    {
        char raw[128]{};
        if (!texture || !Copy(raw, Read<uintptr_t>(texture + 0x14), sizeof(raw) - 1)) return {};
        const auto name = MaterialName(raw);
        const auto it = materialRules.find(name);
        TextureRule rule = it == materialRules.end() ? TextureRule{} : it->second;
        if (!atlasMode || rule.pbr || rule.family || !shader || rule.slice > SurfaceAtlas::Count) return rule;
        unsigned id = rule.slice;
        if (!id)
        {
            const auto has = [&](const char* key) { return name.find(key) != std::string::npos; };
            if (has("marking") || has("sign") || has("decal") || has("drain") || has("glass")) return rule;
            if (has("concrete") || has("concroad")) id = 2;
            else if (has("asphalt") || has("tarmac") || has("roadsmooth") || has("lane_road")) id = 1;
            else if (name == "soil" || name.starts_with("soil_") || has("_soil") || has("brownmud") || has("dirt_dry") || has("mud_soft") || has("dirtroad")) id = 3;
            else if (has("brick")) id = 4;
        }
        if (!id || !AtlasShader(shader)) return rule;
        const auto& profile = SurfaceAtlas::Profiles[id-1];
        const auto code = [](float v) { return 1u + uint32_t(v * 254.f + 0.5f); };
        rule.flags |= Protocol::SurfaceFlags::Pbr;
        // All atlas surfaces are dielectrics. The metallic byte carries wet
        // roughness when the high byte identifies a slice.
        rule.pbr = code(profile.roughness) | (code(profile.wetRoughness) << 8) | (code(profile.reflectance) << 16) |
            (id << 24) | (atlasMode == 2 ? 0x80000000u : 0u);
        return rule;
    }

    void ReadMaterialRules(CIniReader& ini)
    {
        namespace I = Protocol::InstanceFlags;
        namespace S = Protocol::SurfaceFlags;
        atlasMode = std::clamp(int(ini.ReadInteger("DXRMATERIALS", "SurfaceAtlas", 1)), 0, 2);
        const auto read = [&](const char* key, uint32_t family, uint32_t flags, unsigned slice = 0)
        {
            auto names = ini.ReadString("DXRMATERIALS",key,"");
            size_t start = 0;
            while (start < names.size())
            {
                size_t end = names.find(',',start);
                auto name = names.substr(start,end-start);
                name.erase(0,name.find_first_not_of(" \t"));
                name.erase(name.find_last_not_of(" \t")+1);
                if (!name.empty())
                {
                    auto& rule = materialRules[MaterialName(name)];
                    if (family) rule.family = family;
                    if (slice) rule.slice = slice;
                    rule.flags |= flags;
                }
                if (end == std::string::npos) break;
                start = end+1;
            }
        };
        // Seed the existing lookup once. Explicit INI lists below replace
        // the defaults, including exclusions and individual PBR profiles.
        if (atlasMode)
            for (const auto& entry : SurfaceAtlas::Catalog)
                materialRules[std::string(entry.name)].slice = entry.slice;
        read("AtlasAsphalt",0,0,1);
        read("AtlasConcrete",0,0,2);
        read("AtlasSoil",0,0,3);
        read("AtlasBrick",0,0,4);
        read("AtlasExclude",0,0,SurfaceAtlas::Count+1);
        read("Metal",I::Metal,0);
        read("Masonry",I::Masonry,0);
        read("Fabric",I::Fabric,0);
        read("Plastic",I::Plastic,0);
        read("Road",I::Road,0);
        read("Foliage",I::Foliage,0);
        read("Grass",I::Grass,0);
        read("Fence",I::Fence,0);
        read("Dry",0,S::Dry);
        read("IgnoreAlpha",0,S::Opaque);
        read("RemoveBake",0,S::RemoveBake);
        for (int i = 1; i <= 64; ++i)
        {
            const auto section = "DXRPBR" + std::to_string(i);
            auto name = ini.ReadString(section.c_str(), "Texture", "");
            name.erase(0, name.find_first_not_of(" \t"));
            name.erase(name.find_last_not_of(" \t") + 1);
            if (name.empty()) continue;
            // Zero leaves the game's value intact. Codes 1..255 span [0,1].
            const auto encode = [&](const char* key) -> uint32_t
            {
                const float v = ini.ReadFloat(section.c_str(), key, -1.0f);
                return v >= 0.0f && v <= 1.0f ? 1u + uint32_t(v * 254.0f + 0.5f) : 0u;
            };
            const auto packed = encode("Roughness") | (encode("Metallic") << 8) | (encode("F0") << 16);
            if (!packed) continue;
            auto& rule = materialRules[MaterialName(name)];
            rule.flags |= S::Pbr;
            rule.pbr = packed;
        }
    }

    struct FinishParameters
    {
        float mask[3]{}, power = -1.f, gain = -1.f, bump = -1.f;
        bool hasMask = false, specSampler = false, bumpSampler = false;

        unsigned Channel() const
        {
            if (hasMask)
                for (unsigned i=0; i<3; ++i)
                    if (mask[i] == 1.f && mask[(i+1)%3] == 0.f && mask[(i+2)%3] == 0.f)
                        return i+1;
            return 0;
        }
    };

    FinishParameters ReadFinish(uintptr_t shader)
    {
        FinishParameters f;
        const auto hashes = Read<uintptr_t>(shader + 0x34);
        const auto params = Read<uintptr_t>(shader + 0x14);
        const auto count = Read<uint8_t>(shader + 0x1c);
        if (!hashes || !params || count > 32) return f;
        for (unsigned j=0; j<count; ++j)
        {
            float* scalar = nullptr;
            switch (Read<uint32_t>(hashes + j*4))
            {
            case 0x7ff4975cu: // extended plate specular
            case 0x608799c6u: f.specSampler = true; continue; // SpecSampler
            case 0x8c5addc7u: // extended plate normal
            case 0x46b7c64fu: f.bumpSampler = true; continue; // BumpSampler
            case 0xff11711du: // specMapIntMask
                f.hasMask = Copy(f.mask,Read<uintptr_t>(params + j*4),sizeof(f.mask)) &&
                    std::ranges::all_of(f.mask,[](float v){ return v >= 0.f && v <= 1.f; });
                continue;
            case 0x166e0fd1u: scalar = &f.power; break; // specularFactor
            case 0x484a5ebdu: scalar = &f.gain; break; // specularColorFactor
            case 0xf6712b81u: scalar = &f.bump; break; // bumpiness
            default: continue;
            }
            float value;
            if (Copy(&value,Read<uintptr_t>(params + j*4),sizeof(value)) && std::isfinite(value))
                *scalar = value;
        }
        return f;
    }

    bool UsesPackedNormal(uintptr_t shader)
    {
        // Only effects whose pixel shaders choose AG/RG by the sum of A and R.
        char effect[64]{};
        if (!Copy(effect,Read<uintptr_t>(shader+0x44),sizeof(effect)-1)) return false;
        if (auto* suffix = std::strrchr(effect,'.'); suffix && !_stricmp(suffix,".fxc")) *suffix = 0;
        constexpr const char* names[] = {
            "gta_normal", "gta_normal_reflect", "gta_normal_reflect_alpha", "gta_normal_cubemap_reflect",
            "gta_normal_spec", "gta_normal_spec_cubemap_reflect", "gta_normal_spec_reflect",
            "gta_normal_decal", "gta_normal_spec_decal", "gta_normal_reflect_decal", "gta_normal_spec_reflect_decal",
            "gta_decal_normal_only", "gta_glass", "gta_glass_normal_spec_reflect", "gta_trees_extended",
            "gta_ped", "gta_ped_reflect", "gta_hair_sorted_alpha", "gta_hair_sorted_alpha_exp",
            "gta_vehicle_badges", "gta_vehicle_basic", "gta_vehicle_disc", "gta_vehicle_generic",
            "gta_vehicle_interior", "gta_vehicle_licenseplate_ext", "gta_vehicle_mesh", "gta_vehicle_shuts", "gta_vehicle_tire"
        };
        return std::ranges::any_of(names,[&](const char* name){ return !_stricmp(name,effect); });
    }

    void ApplyFinish(const FinishParameters& f, uintptr_t shader, Mesh& mesh)
    {
        namespace S = Protocol::SurfaceFlags;
        if (mesh.normalTexture && f.bumpSampler && ((mesh.surface & S::Skin) || UsesPackedNormal(shader)))
        {
            mesh.surface |= 1u << S::NormalLayoutShift;
            // Native slopes use (sample - 0.5) * bumpiness. The scene uses signed XY.
            if (f.bump >= 0.f && f.bump <= 200.f)
                mesh.surface |= (1u + uint32_t((std::min)(126.f,f.bump*16.f)+0.5f)) << S::NormalScaleShift;
        }
        if (!mesh.specTexture || !f.specSampler || !f.hasMask || (mesh.surface & S::FlakeFinish)) return;
        // The source evaluates dot(spec.rgb, mask) * gain and spec.a * power.
        // Tinted parts reserve the colour word. Keep their one-channel selection.
        const auto channel = f.Channel();
        if (channel) mesh.surface |= S::GlossInAlpha | (channel << S::ReflectanceShift);
        if ((mesh.surface & S::Tint) || f.power < 0.f || f.power > 2048.f || f.gain < 0.f) return;
        // A gain above one is common on pavement. Retain the gloss
        // exponent even when the channel weights need a larger range.
        const auto weights = Protocol::SpecularWeights::Pack(f.mask[0]*f.gain,f.mask[1]*f.gain,f.mask[2]*f.gain);
        mesh.surface |= S::WeightedSpecular | S::GlossInAlpha;
        mesh.specularWeightExponent = uint8_t(weights.exponent);
        mesh.tint = weights.rgb | (uint32_t(std::sqrt(f.power / 2048.f)*255.f + 0.5f) << 24);
        // A strong mask on a broad highlight does not indicate polished glass.
        mesh.maskedFinish = f.power >= 64.f && (EffectNamed(shader,"gta_spec",true) ||
            EffectNamed(shader,"gta_normal_spec",true) || EffectNamed(shader,"gta_normal_spec_reflect",true) ||
            EffectNamed(shader,"gta_normal_spec_cubemap_reflect",true));
    }

    void SurfaceProperties(uintptr_t shader, Mesh& mesh)
    {
        namespace S = Protocol::SurfaceFlags;
        namespace I = Protocol::InstanceFlags;
        const auto finish = (mesh.normalTexture || mesh.specTexture) ? ReadFinish(shader) : FinishParameters{};
        if (EffectNamed(shader,"gta_vehicle_interior",true) || EffectNamed(shader,"gta_vehicle_interior2",true))
            mesh.surface |= S::Dry | S::Interior;
        if (mesh.materialFlags & I::CarPaint)
        {
            mesh.surface |= S::FlakeFinish | (finish.Channel() << S::ReflectanceShift);
            const auto hashes = Read<uintptr_t>(shader + 0x34);
            const auto params = Read<uintptr_t>(shader + 0x14);
            const auto count = Read<uint8_t>(shader + 0x1c);
            for (unsigned j = 0; hashes && j < count && j < 32; ++j)
            {
                const auto hash = Read<uint32_t>(hashes + j * 4);
                if (hash == 0x185f047cu) // matDiffuseColor
                {
                    mesh.paintShader = shader;
                    mesh.paintParameter = j + 1;
                }
                else if (params && hash == 0x5e0e088cu) // matDiffuseColor2
                {
                    // The deferred shader masks the film on matte trim with c72.w.
                    float color[4];
                    if (Copy(color,Read<uintptr_t>(params+j*4),sizeof(color)) && std::isfinite(color[3]))
                        mesh.paintCoverage = std::clamp(color[3]*20.f,0.f,1.f);
                }
            }
        }
        if (EffectNamed(shader,"gta_vehicle_paint3",true)) mesh.surface |= S::Livery;
        if (EffectNamed(shader,"gta_ped_skin",true) || EffectNamed(shader,"gta_ped_skin_blendshape",true))
            mesh.surface |= S::Skin | S::Opaque | (1u << S::NormalLayoutShift) | S::GlossInAlpha |
                (finish.Channel() << S::ReflectanceShift);
        if (EffectNamed(shader,"gta_wire",true)) mesh.surface |= S::Dry;
        if (EffectNamed(shader,"gta_mirror",true))
        {
            mesh.materialFlags |= I::Metal;
            mesh.surface |= S::Pbr | S::Dry | S::Opaque;
            mesh.pbr = 1u | (255u << 8u) | (255u << 16u);
        }
        if (EffectNamed(shader,"gta_terrain",false))
            mesh.surface |= S::Livery;
        mesh.emitterCover = EffectNamed(shader,"gta_vehicle_lights",true);
        const bool wheel = EffectNamed(shader,"gta_vehicle_tire",true);
        if (wheel || mesh.surface & S::Interior || mesh.plate || EffectNamed(shader,"gta_vehicle_badges",true) ||
            EffectNamed(shader,"gta_vehicle_shuts",true) || EffectNamed(shader,"gta_vehicle_mesh",true) ||
            mesh.emitterCover || EffectNamed(shader,"gta_vehicle_nosplash",true) ||
            EffectNamed(shader,"gta_vehicle_vehglass",true))
        {
            const auto hashes = Read<uintptr_t>(shader+0x34), params = Read<uintptr_t>(shader+0x14);
            const auto count = Read<uint8_t>(shader+0x1c);
            for (unsigned j = 0; hashes && params && j < count && j < 32; ++j)
            {
                if (Read<uint32_t>(hashes+j*4) != 0x185f047cu) continue; // matDiffuseColor
                if (wheel)
                {
                    // The tyre and rim can share a preset with distinct
                    // palette bindings, including on the same wheel.
                    mesh.paintShader = shader;
                    mesh.paintParameter = j + 1;
                    mesh.surface |= S::Tint;
                    mesh.tint = 0xffffffu;
                }
                float rgb[3]{};
                if (Copy(rgb,Read<uintptr_t>(params+j*4),sizeof(rgb)) &&
                    std::ranges::all_of(rgb,[](float c){ return c >= 0 && c <= 1.f; }))
                {
                    mesh.surface |= S::Tint;
                    mesh.tint = 0;
                    for (int k = 0; k < 3; ++k) mesh.tint |= uint32_t(rgb[k]*255.f+0.5f) << (8*k);
                }
                break;
            }
        }
        ApplyFinish(finish,shader,mesh);
        if ((!atlasMode && materialRules.empty()) || !mesh.grcTexture || mesh.emissive || mesh.storefront) return;
        const auto rule = MaterialRule(mesh.grcTexture, shader);
        mesh.surface |= rule.flags;
        mesh.pbr = rule.pbr;
        // DXR only. Bits 24..26 hold the profile, 27..28 the channel
        // (0 absent, 1..3 RGB), and 31 the inspection switch.
        if (mesh.specTexture && (mesh.pbr >> 24))
            mesh.pbr |= finish.Channel() << 27;
        if (rule.family && !(mesh.materialFlags & (I::ThinGlass|I::CarPaint|I::Hair|I::VehicleLamp)))
            mesh.materialFlags = rule.family;
    }

    // Name hints apply only to unambiguous texture families. The real normal
    // and gloss maps stay authoritative for mixed and unclassified surfaces.
    uint32_t MaterialFamily(uintptr_t shader, uintptr_t texture, bool cutout)
    {
        namespace I = Protocol::InstanceFlags;
        if (EffectNamed(shader, "gta_vehicle_lightsemissive", true)) return I::VehicleLamp;
        if (EffectNamed(shader, "gta_vehicle_paint1", true) || EffectNamed(shader, "gta_vehicle_paint2", true) ||
            EffectNamed(shader, "gta_vehicle_paint3", true)) return I::CarPaint;
        if (EffectNamed(shader, "gta_glass", true) || EffectNamed(shader, "gta_vehicle_vehglass", true) ||
            EffectNamed(shader, "gta_glass_spec", true) || EffectNamed(shader, "gta_glass_normal_spec_reflect", true) ||
            EffectNamed(shader, "gta_glass_reflect", true) || EffectNamed(shader, "gta_alpha", true) ||
            EffectNamed(shader, "gta_normal_alpha", true) || EffectNamed(shader, "gta_spec_alpha", true) ||
            EffectNamed(shader, "gta_normal_spec_alpha", true))
            return I::ThinGlass;
        if (EffectNamed(shader, "gta_hair_sorted_alpha", true) || EffectNamed(shader, "gta_hair_sorted_alpha_exp", true)) return I::Hair;
        if (EffectNamed(shader, "gta_cutout_fence", true)) return I::Fence;
        if (EffectNamed(shader, "gta_grass", true)) return I::Grass;
        if (cutout && (EffectNamed(shader, "gta_trees", true) || EffectNamed(shader, "gta_trees_extended", true))) return I::Foliage;
        char name[96]{};
        if (!texture || !Copy(name, Read<uintptr_t>(texture + 0x14), sizeof(name)-1)) return 0;
        for (auto& ch : name) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        auto has = [&](const char* key) { return std::strstr(name, key) != nullptr; };
        if (cutout && (has("grass") || has("weed"))) return I::Grass;
        if (cutout && (has("leaf") || has("leaves") || has("bush"))) return I::Foliage;
        if (cutout && (has("fence") || has("chainlink"))) return I::Fence;
        if (has("chrome") || has("steel") || has("metal") || has("alumin")) return I::Metal;
        if (has("brick") || has("concrete") || has("stonewall")) return I::Masonry;
        if (has("cloth") || has("fabric") || has("denim")) return I::Fabric;
        if (has("plastic") || has("rubber")) return I::Plastic;
        if (has("asphalt") || has("tarmac") || has("road")) return I::Road;
        return 0;
    }

    bool ReadVertexNormal(const MeshSource& source, uintptr_t vertex, uint32_t& packed)
    {
        const auto address = vertex + source.normalOffset;
        float v[3]{};
        if (source.normalType == D3DDECLTYPE_SHORT4N)
        {
            int16_t xyz[3];
            if (!Copy(xyz,address,sizeof(xyz))) return false;
            for (int j=0; j<3; ++j) v[j] = xyz[j]/32767.f;
        }
        else if (source.normalType == D3DDECLTYPE_DEC3N || source.normalType == D3DDECLTYPE_UBYTE4N)
        {
            uint32_t word;
            if (!Copy(&word,address,sizeof(word))) return false;
            for (int j=0; j<3; ++j)
            {
                if (source.normalType == D3DDECLTYPE_DEC3N)
                {
                    const int value = int((word >> (10*j)) & 1023u);
                    v[j] = (value >= 512 ? value-1024 : value)/511.f;
                }
                else v[j] = float((word >> (8*j)) & 255u)*(2.f/255.f)-1.f;
            }
        }
        else if (!Copy(v,address,sizeof(v))) return false;
        Vector n{v[0],v[1],v[2]};
        const float length2 = Dot(n,n);
        if (!(length2 >= 0.25f && length2 <= 2.25f)) return false;
        if (source.hasFragmentTransform)
        {
            const auto& m = source.fragmentTransform;
            const Vector a{m[0],m[3],m[6]}, b{m[1],m[4],m[7]}, c{m[2],m[5],m[8]};
            n = Vector{Dot(Cross(b,c),n),Dot(Cross(c,a),n),Dot(Cross(a,b),n)};
            if (!(Dot(n,n) > 1e-12f) || !std::isfinite(Dot(n,n))) return false;
        }
        packed = Protocol::PackOctNormal(n.x,n.y,n.z);
        return true;
    }

    std::shared_ptr<const Mesh> CopyMesh(const MeshSource& source, bool& groundFilteredOut, const std::vector<std::array<float,3>>& morph,
        std::span<const uint16_t> boneMap)
    {
        std::vector<uint16_t> indices(source.indexCount);
        if (!Copy(indices.data(), source.indices, indices.size() * sizeof(uint16_t)))
            return {};
        auto mesh = std::make_shared<Mesh>();
        mesh->indices.assign(indices.begin(), indices.end());
        if (std::any_of(indices.begin(), indices.end(), [&](uint16_t i) { return i >= source.vertexCount; }))
            return {};
        mesh->positions.resize(source.vertexCount);
        mesh->normalType = source.normalType;
        if (source.captureNormals) mesh->normals.resize(source.vertexCount);
        if (source.uvType)
            mesh->uvs.resize(source.vertexCount);
        mesh->plate = source.uvType && !source.emissive && !source.decal &&
            EffectNamed(source.shader,"gta_vehicle_licenseplate_ext",true);
        const bool texturedTrim = mesh->plate || (source.uvType && !source.emissive && !source.decal &&
            EffectNamed(source.shader,"gta_vehicle_mesh",true));
        const bool secondUV = source.uv1Type && source.uvType && !source.emissive && !source.decal &&
            (EffectNamed(source.shader,"gta_vehicle_paint1",true) || EffectNamed(source.shader,"gta_vehicle_paint2",true) ||
             EffectNamed(source.shader,"gta_vehicle_paint3",true) || texturedTrim);
        mesh->vertexTint = source.hasColor && !source.emissive && !source.decal &&
            (texturedTrim || EffectNamed(source.shader,"gta_vehicle_badges",true));
        if (secondUV) mesh->surface |= Protocol::SurfaceFlags::SecondUV;
        if (source.damageWeights) mesh->surface |= Protocol::SurfaceFlags::DamageWeights;
        // The glass VS passes vertex RGB but replaces the channel index in A with one.
        if (secondUV || mesh->vertexTint || source.damageWeights || (source.hasColor &&
            (source.emissive || source.decal || EffectNamed(source.shader,"gta_vehicle_vehglass",true))))
            mesh->colors.resize(source.vertexCount);
        if (source.hasSkinning) mesh->skin.resize(source.vertexCount);
        const size_t last = size_t(source.vertexCount) * source.stride;
        if (last > UINTPTR_MAX - source.vertices)
            return {};
        // Lightweight persistent 3-worker pool for parallel CPU vertex/normal/UV/skin unpacking on large meshes.
        struct MeshWorkerPool
        {
            std::mutex mtx;
            std::condition_variable cvStart, cvDone;
            std::vector<std::thread> workers;
            std::function<void(size_t, size_t)> currentJob;
            size_t totalItems = 0;
            size_t chunkCount = 0;
            std::atomic<size_t> nextChunk{ 0 };
            uint64_t generation = 0;
            size_t activeWorkers = 0;
            bool stopping = false;

            void EnsureStarted()
            {
                if (!workers.empty()) return;
                const unsigned hw = std::thread::hardware_concurrency();
                const unsigned count = hw > 4 ? 3u : (hw > 2 ? hw - 1u : 1u);
                workers.reserve(count);
                for (unsigned i = 0; i < count; ++i)
                {
                    workers.emplace_back([this]
                    {
                        uint64_t seenGen = 0;
                        for (;;)
                        {
                            std::function<void(size_t, size_t)> job;
                            size_t nItems = 0, nChunks = 0;
                            {
                                std::unique_lock lock(mtx);
                                cvStart.wait(lock, [&] { return stopping || generation != seenGen; });
                                if (stopping) return;
                                seenGen = generation;
                                job = currentJob;
                                nItems = totalItems;
                                nChunks = chunkCount;
                            }
                            for (;;)
                            {
                                const size_t ci = nextChunk.fetch_add(1, std::memory_order_relaxed);
                                if (ci >= nChunks) break;
                                const size_t beg = (ci * nItems) / nChunks;
                                const size_t end = ((ci + 1) * nItems) / nChunks;
                                if (beg < end) job(beg, end);
                            }
                            {
                                std::lock_guard lock(mtx);
                                if (--activeWorkers == 0)
                                    cvDone.notify_one();
                            }
                        }
                    });
                }
            }

            void ParallelFor(size_t nItems, const std::function<void(size_t, size_t)>& fn)
            {
                EnsureStarted();
                const size_t nChunks = workers.size() + 1;
                {
                    std::lock_guard lock(mtx);
                    currentJob = fn;
                    totalItems = nItems;
                    chunkCount = nChunks;
                    nextChunk.store(0, std::memory_order_relaxed);
                    activeWorkers = workers.size();
                    ++generation;
                }
                cvStart.notify_all();
                for (;;)
                {
                    const size_t ci = nextChunk.fetch_add(1, std::memory_order_relaxed);
                    if (ci >= nChunks) break;
                    const size_t beg = (ci * nItems) / nChunks;
                    const size_t end = ((ci + 1) * nItems) / nChunks;
                    if (beg < end) fn(beg, end);
                }
                std::unique_lock lock(mtx);
                cvDone.wait(lock, [&] { return activeWorkers == 0; });
            }

            ~MeshWorkerPool()
            {
                {
                    std::lock_guard lock(mtx);
                    stopping = true;
                }
                cvStart.notify_all();
                for (auto& t : workers)
                    if (t.joinable()) t.join();
            }
        };
        static MeshWorkerPool meshPool;

        // Some trim charts span less than one half-float step across a
        // whole panel. Choose the encoding before deriving tangent frames.
        std::vector<std::array<float,2>> trimUV;
        if (texturedTrim && source.uvType == 1) trimUV.resize(source.vertexCount);

        std::atomic<bool> vertexFailed{ false };
        std::atomic<bool> normalsFailed{ false };
        const bool hasNormals = !mesh->normals.empty();
        auto processVertexRange = [&](size_t beg, size_t end)
        {
            for (size_t i = beg; i < end; ++i)
            {
                if (vertexFailed.load(std::memory_order_relaxed)) return;
                const uintptr_t vAddr = source.vertices + i * source.stride;
                auto& position = mesh->positions[i];
                if (!Copy(position.data(), vAddr + source.positionOffset, sizeof(position)) ||
                    !std::all_of(position.begin(), position.end(), [](float v) { return std::isfinite(v); }))
                {
                    vertexFailed.store(true, std::memory_order_relaxed);
                    return;
                }
                if (!morph.empty())
                    for (int axis = 0; axis < 3; ++axis) position[axis] += morph[i][axis];
                if (source.hasFragmentTransform)
                {
                    const auto p = position;
                    const auto& m = source.fragmentTransform;
                    for (int c = 0; c < 3; ++c)
                    {
                        position[c] = p[0] * m[c] + p[1] * m[3 + c] + p[2] * m[6 + c] + m[9 + c];
                        if (!std::isfinite(position[c]))
                        {
                            vertexFailed.store(true, std::memory_order_relaxed);
                            return;
                        }
                    }
                }
                if (hasNormals && !normalsFailed.load(std::memory_order_relaxed) &&
                    !ReadVertexNormal(source, vAddr, mesh->normals[i]))
                    normalsFailed.store(true, std::memory_order_relaxed);
                if (secondUV && mesh->vertexTint)
                {
                    // The native mesh shader multiplies s0 by vertex RGB.
                    // Keep the independent dirt coordinates in the same word.
                    const uint32_t c = Read<uint32_t>(vAddr + source.colorOffset);
                    const uint32_t r = source.rgbaColor ? c & 255u : (c>>16)&255u;
                    const uint32_t b = source.rgbaColor ? (c>>16)&255u : c & 255u;
                    const auto channel = [](uint32_t x) { return (x+8u)/17u; };
                    const auto coord = [&](unsigned axis) {
                        float x;
                        if (source.uv1Type == 2)
                        {
                            const auto h = Read<uint16_t>(vAddr + source.uv1Offset + axis*2);
                            x = std::bit_cast<float>((uint32_t(h & 0x8000u)<<16) |
                                ((uint32_t(h & 0x7fffu)<<13) + (112u<<23)));
                        }
                        else x = Read<float>(vAddr + source.uv1Offset + axis*4);
                        return std::isfinite(x) ? uint32_t(std::clamp(x*256.f+512.5f,0.f,1023.f)) : 512u;
                    };
                    mesh->colors[i] = coord(0) | (coord(1)<<10) | (channel(r)<<20) |
                        (channel((c>>8)&255u)<<24) | (channel(b)<<28);
                }
                else if (secondUV)
                {
                    if (source.uv1Type == 2) mesh->colors[i] = Read<uint32_t>(vAddr + source.uv1Offset);
                    else
                    {
                        float uv[2]{};
                        if (Copy(uv, vAddr + source.uv1Offset, sizeof(uv))) mesh->colors[i] = PackHalf2(uv[0], uv[1]);
                    }
                }
                else if (!source.damageWeights && !mesh->colors.empty())
                {
                    uint32_t argb = 0xffffffffu;
                    Copy(&argb, vAddr + source.colorOffset, sizeof(argb));
                    mesh->colors[i] = source.rgbaColor ? argb : (argb & 0xff00ff00u) | ((argb & 0xffu) << 16) | ((argb >> 16) & 0xffu);
                }
                if (source.uvType == 1)
                {
                    float uv[2]{};
                    if (Copy(uv, vAddr + source.uvOffset, sizeof(uv)))
                    {
                        if (!trimUV.empty()) trimUV[i] = {uv[0],uv[1]};
                        else mesh->uvs[i] = PackHalf2(uv[0], uv[1]);
                    }
                }
                else if (source.uvType == 2)
                {
                    uint32_t half2 = 0;
                    if (Copy(&half2, vAddr + source.uvOffset, sizeof(half2)))
                        mesh->uvs[i] = half2;
                }
                if (source.hasSkinning)
                {
                    uint8_t bw[4]{ 255 }, bi[4]{};
                    if ((source.weightOffset == UINT16_MAX || Copy(bw, vAddr + source.weightOffset, 4)) && Copy(bi, vAddr + source.indexOffset, 4))
                    {
                        SceneSkin::Decode(bw, bi, source.packedWeights, source.packedIndices,
                            source.vehicleLamp || source.weightOffset == UINT16_MAX);
                        if (source.damageWeights)
                        {
                            int a = 0, b = 1;
                            if (bw[b] > bw[a]) std::swap(a, b);
                            for (int j = 2; j < 4; ++j)
                                if (bw[j] > bw[a]) { b = a; a = j; }
                                else if (bw[j] > bw[b]) b = j;
                            mesh->colors[i] = bi[a] | (uint32_t(bi[b]) << 8) | (uint32_t(bw[a]) << 16) | (uint32_t(bw[b]) << 24);
                        }
                        auto& sv = mesh->skin[i];
                        if (SceneSkin::Resolve(sv.bones, bw, bi, boneMap))
                            std::copy_n(bw, 4, sv.weights);
                    }
                    else vertexFailed.store(true, std::memory_order_relaxed);
                }
            }
        };
        if (mesh->positions.size() >= 512)
            meshPool.ParallelFor(mesh->positions.size(), processVertexRange);
        else
            processVertexRange(0, mesh->positions.size());
        if (vertexFailed.load(std::memory_order_relaxed))
            return {};
        if (!trimUV.empty())
        {
            // Tiled charts need their original range. Ignore unused vertices
            // in a shared buffer when deciding for this draw.
            mesh->unitUV = std::ranges::all_of(indices,[&](uint16_t i) {
                return RenderScene::InUnitUV(trimUV[i][0],trimUV[i][1]);
            });
            for (auto i : indices)
            {
                const auto [u,v] = trimUV[i];
                mesh->uvs[i] = mesh->unitUV ? RenderScene::PackUnitUV(u,v) : PackHalf2(u,v);
            }
        }
        // Shared vertex buffers include vertices outside this draw. Validate
        // only referenced lanes, without mixing bind and posed coordinates.
        if (source.hasSkinning)
            for (auto index : indices)
            {
                const auto& sv = mesh->skin[index];
                if (!(sv.weights[0] | sv.weights[1] | sv.weights[2] | sv.weights[3]))
                {
                    mesh->skin.clear();
                    mesh->influences.reset();
                    break;
                }
                for (int j = 0; j < 4; ++j)
                    if (sv.weights[j]) mesh->influences[sv.bones[j]] = true;
            }
        if (source.rigidObjectRoot)
        {
            // An invalid weight or palette index above clears the skin.
            // Only admit verified root-bound geometry to the rigid cache.
            if (!mesh->FitsSkeleton(1)) return {};
            std::vector<SkinVertex>().swap(mesh->skin);
            mesh->influences.reset();
        }
        if (normalsFailed.load(std::memory_order_relaxed))
            mesh->normals.clear();
        if (source.groundOnly)
        {
            const auto vertex = [&](uint32_t index)
            {
                const auto& p = mesh->positions[index];
                return Vector{ p[0], p[1], p[2] };
            };
            constexpr float minGroundNormalZ = 0.65f;
            size_t kept = 0;
            for (size_t i = 0; i < mesh->indices.size(); i += 3)
            {
                const auto a = vertex(mesh->indices[i]);
                const auto normal = Cross(vertex(mesh->indices[i + 1]) - a, vertex(mesh->indices[i + 2]) - a);
                const float areaSquared = Dot(normal, normal);
                if (areaSquared > 1e-8f && normal.z * normal.z >= minGroundNormalZ * minGroundNormalZ * areaSquared)
                {
                    mesh->indices[kept++] = mesh->indices[i];
                    mesh->indices[kept++] = mesh->indices[i + 1];
                    mesh->indices[kept++] = mesh->indices[i + 2];
                }
            }
            if (kept == 0)
            {
                groundFilteredOut = true;
                return {};
            }
            if (kept != mesh->indices.size())
            {
                mesh->indices.resize(kept);
                std::vector<uint32_t> remap(mesh->positions.size(), UINT32_MAX);
                for (const auto index : mesh->indices)
                    remap[index] = 0;
                uint32_t vertices = 0;
                for (uint32_t index = 0; index < remap.size(); ++index)
                {
                    if (remap[index] == UINT32_MAX)
                        continue;
                    remap[index] = vertices;
                    mesh->positions[vertices] = mesh->positions[index];
                    if (!mesh->normals.empty()) mesh->normals[vertices] = mesh->normals[index];
                    if (source.uvType)
                        mesh->uvs[vertices] = mesh->uvs[index];
                    if (!mesh->colors.empty())
                        mesh->colors[vertices] = mesh->colors[index];
                    ++vertices;
                }
                for (auto& index : mesh->indices)
                    index = remap[index];
                mesh->positions.resize(vertices);
                if (!mesh->normals.empty()) mesh->normals.resize(vertices);
                if (source.uvType)
                    mesh->uvs.resize(vertices);
                if (!mesh->colors.empty())
                    mesh->colors.resize(vertices);
            }
        }
        // GTA IV stores lighting/AO (artificial, natural, AO) in vertex color rather than RGB albedo,
        // so keep a neutral diffuse fallback when a mesh has no diffuse texture.
        mesh->albedoRgb8 = 0x00787878u;
        if (source.uvType && source.shader)
        {
            FindMaterialTextures(source.shader, *mesh);
            if (!source.emissive && !source.storefront && mesh->diffuseParameter)
            {
                const auto sampler = Read<uintptr_t>(mesh->diffuseParameter);
                mesh->ticker = TickerBacking(sampler) || (sampler != mesh->grcTexture && TickerBacking(mesh->grcTexture));
            }
        }
        mesh->cutout = source.cutout;
        mesh->materialFlags = MaterialFamily(source.shader, mesh->grcTexture, source.cutout);
        // Freestanding alpha artwork uses coverage, not glass absorption.
        // Projected overlays still use the receiver's decal path.
        mesh->printedSheet = !source.decal && !source.emissive && source.uvType &&
            (mesh->materialFlags & Protocol::InstanceFlags::ThinGlass) && AlphaPreset(source.shader);
        if (!source.emissive && !source.storefront && source.shader) SurfaceProperties(source.shader,*mesh);
        if (source.decal && !source.emissive && source.uvType && source.shader &&
            (LayerPreset(source.shader) || AlphaPreset(source.shader)))
        {
            mesh->materialFlags |= Protocol::InstanceFlags::Layer;
            if (EffectNamed(source.shader,"gta_decal_dirt",true))
            {
                mesh->vertexTint = true;
                mesh->tint = ReadDirtDecalMask(source.shader);
            }
        }
        if (mesh->materialFlags & (Protocol::InstanceFlags::ThinGlass | Protocol::InstanceFlags::Hair |
            Protocol::InstanceFlags::Grass | Protocol::InstanceFlags::Foliage | Protocol::InstanceFlags::Fence)) mesh->cutout = true;
        mesh->decal = source.decal;
        mesh->storefront = source.storefront;
        mesh->emissive = source.emissive;
        mesh->emissiveNight = source.emissiveNight;
        mesh->emissiveOnly = source.emissiveOnly;
        // Until a placement has a live image, keep the overlay opaque.
        // At publication the intact screen gets both native passes.
        mesh->additiveBlend = mesh->scriptDisplay ? 0u : source.additiveBlend;
        if (source.trafficSignal)
        {
            mesh->signalAxis = { 1, 0, 0 };
            if (source.hasFragmentTransform)
                std::copy_n(source.fragmentTransform.begin(), 3, mesh->signalAxis.begin());
        }
        if (source.emissive)
        {
            mesh->window = EffectNamed(source.shader, "gta_glass_emissivenight", true) ||
                EffectNamed(source.shader, "gta_glass_emissive", true);
            mesh->facade = !mesh->ticker && (EffectNamed(source.shader,"gta_emissive",true) ||
                EffectNamed(source.shader,"gta_emissivenight",true));
            // grmShaderFx +0x34 holds hashes in the same order as the material parameter pointers at +0x14.
            // A missing parameter can use the observed draw gain. An explicit
            // zero is a valid unlit material, even if a sibling lens is lit.
            if (mesh->materialFlags & Protocol::InstanceFlags::VehicleLamp) mesh->emissiveMultiplier = -1.f;
            constexpr uint32_t emissiveMultiplierHash = 0x5eebed48u;
            const auto hashes = Read<uintptr_t>(source.shader + 0x34);
            const auto params = Read<uintptr_t>(source.shader + 0x14);
            const auto count = Read<uint8_t>(source.shader + 0x1c);
            auto& sign = mesh->signMaterial;
            sign.shader = source.shader;
            sign.params = params;
            for (uint8_t i = 0; hashes && params && i < count && i < 32; ++i)
            {
                const auto hash = Read<uint32_t>(hashes + size_t(i) * 4);
                if (hash == 0xd79bfc1eu) sign.u = i; // globalAnimUV0
                if (hash == 0xba54c190u) sign.v = i; // globalAnimUV1
                if (hash == emissiveMultiplierHash)
                {
                    sign.gain = i;
                    float value{};
                    if (Copy(&value, Read<uintptr_t>(params + size_t(i) * 4), sizeof(value)) &&
                        std::isfinite(value) && value >= 0.0f && value <= 255.0f)
                        mesh->emissiveMultiplier = value;
                }
            }
        }
        if (source.trafficSignal && EffectNamed(source.shader, "gta_normal_spec_reflect_emissive", true))
        {
            // PS 11B writes a peak of 12 for all three phases. The underlying
            // fixture carries baked lighting in vertex RGB, not the disc tint.
            mesh->signalDisc = true;
            mesh->emissiveMultiplier = 12.0f;
            mesh->colors.clear();
        }
        if (source.storefront)
        {
            float largest = 0.0f;
            const auto vertex = [&](uint32_t i)
            {
                const auto& p = mesh->positions[i];
                return Vector{ p[0], p[1], p[2] };
            };
            for (size_t i = 0; i < mesh->indices.size(); i += 3)
            {
                const auto a = vertex(mesh->indices[i]);
                const auto cross = Cross(vertex(mesh->indices[i + 1]) - a, vertex(mesh->indices[i + 2]) - a);
                const float areaSquared = Dot(cross, cross);
                if (areaSquared > largest)
                {
                    largest = areaSquared;
                    mesh->storefrontTriangle = { mesh->indices[i], mesh->indices[i + 1], mesh->indices[i + 2] };
                }
            }
        }
        mesh->buildingBone = source.buildingBone;
        mesh->id = ++nextMeshId;
        return mesh;
    }

    struct DrawableGeometry
    {
        uintptr_t geometry;
        uintptr_t shader;
        bool cutout;
        bool decal;
        bool storefront;
        bool emissive;
        bool emissiveNight;
        bool emissiveOnly;
        uint32_t additiveBlend;
        bool trafficSignal;
        uint8_t buildingBone = 0;
    };

    enum class DrawableMeshes { World, WorldAndStorefronts, GroundAndStorefronts, Storefronts, PedProp, Ped };

    bool EffectNamed(uintptr_t shader, const char* effect, bool allowAlpha = false)
    {
        // grmShaderFx holds the effect name and preset name at +0x44 and +0x48.
        const size_t length = std::strlen(effect);
        for (const uintptr_t offset : { 0x44u, 0x48u })
        {
            char name[64]{};
            const auto address = Read<uintptr_t>(shader + offset);
            if (length >= sizeof(name) || !Copy(name, address, sizeof(name) - 1) || _strnicmp(name, effect, length))
                continue;
            const char* suffix = name + length;
            // ProLaps lettering and SHARK text use separate _alpha presets over an emissive backing.
            if (allowAlpha && !_strnicmp(suffix, "_alpha", 6)) suffix += 6;
            if (!*suffix || !_stricmp(suffix, ".sps") || !_stricmp(suffix, ".fxc")) return true;
        }
        return false;
    }

    // Other strong emitters on the same lamp assembly use different textures.
    bool IsSignalLens(uintptr_t shader)
    {
        if (!EffectNamed(shader, "gta_emissivestrong") && !EffectNamed(shader, "gta_normal_spec_reflect_emissive", true))
            return false;
        const auto params = Read<uintptr_t>(shader + 0x14);
        const auto types = Read<uintptr_t>(shader + 0x24);
        const auto count = Read<uint8_t>(shader + 0x1c);
        for (unsigned i = 0; params && types && i < count && i < 32; ++i)
        {
            if (Read<uint8_t>(types + i) != 0)
                continue;
            const auto tex = Read<uintptr_t>(params + i * sizeof(uintptr_t));
            char name[sizeof("BM_traff_colors")]{};
            if (tex && Copy(name, Read<uintptr_t>(tex + 0x14), sizeof(name)) &&
                _strnicmp(name, "BM_traff_colors", sizeof(name)) == 0)
                return true;
        }
        return false;
    }

    // Forward draw observations cross from the render thread to scene collection.
    // Match actual model, triangle count and s0, never a shader name or texture alone.
    constexpr uint32_t ObservedAlpha = 1u; // internal only, never a protocol blend flag
    struct AdditiveDraw
    {
        uint32_t blend;
        uint64_t seen;
    };
    using AdditiveDraws = std::unordered_map<uint64_t, AdditiveDraw>;
    std::mutex additiveMutex;
    AdditiveDraws observedAdditive, collectedAdditive;
    std::unordered_set<uint16_t> additiveModels;

    uint64_t AdditiveKey(uint16_t model, uint32_t primitives, uintptr_t texture)
    {
        return (uint64_t(model) << 48) | (uint64_t(primitives) << 32) | texture;
    }

    uint32_t ObservedBlend(uint16_t model, uintptr_t geometry, uintptr_t shader)
    {
        if (!additiveModels.contains(model)) return 0;
        const auto count = Read<uint32_t>(geometry + 0x2c) / 3;
        if (!count || count > 65535) return 0;
        Mesh material{};
        FindMaterialTextures(shader, material);
        if (!material.grcTexture) return 0;
        const auto texture = Read<uintptr_t>(material.grcTexture + 0x18);
        const auto found = collectedAdditive.find(AdditiveKey(model, count, texture));
        return found == collectedAdditive.end() ? 0u : found->second.blend;
    }

    // Each drawable is visited once per collection even if hundreds of entities use it. LOD slot zero is often
    // the highest detail; when it is absent the first resident list is used.
    // Opaque, decals and cutouts are scene geometry. Reflective storefronts in bucket 1 are only ray receivers.
    std::vector<DrawableGeometry> ReadDrawableGeometries(uintptr_t drawable, uint16_t modelId, uint32_t& skipped, DrawableMeshes selection,
        bool includeOpaqueFragment, bool animatedBuilding, bool distantVehicle)
    {
        std::vector<DrawableGeometry> result;
        const auto group = Read<uintptr_t>(drawable + 8);
        const auto shaders = Read<uintptr_t>(group + 8);
        const auto shaderCount = Read<uint16_t>(group + 0xc);
        if (!shaders || !shaderCount)
            return result;
        // Preserve the detailed slot for nearby vehicles. Prefer the
        // intermediate streamed models in the extended camera range.
        constexpr int trafficOrder[] = {1,2,0,3};
        for (int slot = 0; slot < 4; ++slot)
        {
            const int lod = distantVehicle ? trafficOrder[slot] : slot;
            const auto list = Read<uintptr_t>(drawable + 0x40 + lod * 4);
            const auto models = Read<uintptr_t>(list);
            const auto count = Read<uint16_t>(list + 4);
            if (!models || !count || count > 32)
                continue;
            for (uint16_t i = 0; i < count; ++i)
            {
                const auto model = Read<uintptr_t>(models + i * sizeof(uintptr_t));
                const auto geometries = Read<uintptr_t>(model + 4);
                const auto shaderIds = Read<uintptr_t>(model + 0x10);
                const auto geometryCount = Read<uint16_t>(model + 0x1a);
                // The high byte of the model's bone mapping selects a rigid
                // attachment. Zero is the building shell in entity space.
                const auto bone = animatedBuilding ? Read<uint8_t>(model + 0x17) : uint8_t(0);
                if (!geometries || !shaderIds || geometryCount > 4096)
                    continue;
                for (uint16_t j = 0; j < geometryCount; ++j)
                {
                    const auto shaderId = Read<uint16_t>(shaderIds + j * 2);
                    const auto shader = shaderId < shaderCount ? Read<uintptr_t>(shaders + shaderId * sizeof(uintptr_t)) : 0;
                    const auto bucket = shader ? Read<uint8_t>(shader + 9) : uint8_t(255);
                    const bool storefront = selection != DrawableMeshes::World && bucket == 1 && EffectNamed(shader, "gta_glass_reflect");
                    // Standalone poles and fragment fixtures write opaque depth before their bucket 4
                    // glow pass. Only the explicit alpha preset needs the usual forward handling.
                    const bool reflectiveFixture = bucket == 4 && EffectNamed(shader, "gta_normal_spec_reflect_emissive", true);
                    const bool opaqueFixture = reflectiveFixture &&
                        (selection == DrawableMeshes::WorldAndStorefronts || selection == DrawableMeshes::PedProp) &&
                        !EffectNamed(shader, "gta_normal_spec_reflect_emissive_alpha");
                    const bool keepFixture = opaqueFixture || (includeOpaqueFragment && reflectiveFixture);
                    const bool nightEmission = EffectNamed(shader, "gta_emissivenight", true) ||
                        EffectNamed(shader, "gta_glass_emissivenight", true) ||
                        EffectNamed(shader, "gta_normal_spec_reflect_emissivenight");
                    const bool signalAtlas = bucket == 4 && IsSignalLens(shader);
                    const bool signal = signalAtlas && !reflectiveFixture;
                    const auto geometry = Read<uintptr_t>(geometries + j * sizeof(uintptr_t));
                    if (!geometry || !shader) continue;
                    // BM_NYtraflite6d has an opaque lens underneath the late signal disc.
                    // Keep that surface for unlit rows and trace the phased layer separately.
                    if (signalAtlas && reflectiveFixture)
                        result.push_back({ geometry, shader, true, false, false, true, false, true, 0u, true, bone });
                    // Strong neon (including 60 Diner) also works before the first visible draw.
                    // Reflective lamp housings share their shader with bulbs, so require a live
                    // positive additive pass for those instead of making entire poles glow.
                    const bool strong = !signal && EffectNamed(shader, "gta_emissivestrong", true);
                    const bool forward = bucket != 0 && bucket != 2 && bucket != 3;
                    uint32_t additiveBlend = !signalAtlas && !storefront && (forward || bucket == 2 || bucket == 3) ?
                        ObservedBlend(modelId, geometry, shader) : 0u;
                    const bool alphaDraw = additiveBlend == ObservedAlpha;
                    if (alphaDraw) additiveBlend = 0;
                    const bool badge = EffectNamed(shader,"gta_vehicle_badges",true);
                    const bool overlay = (bucket == 2 || alphaDraw) && (LayerPreset(shader) || AlphaPreset(shader));
                    if (strong && !additiveBlend) additiveBlend = Protocol::Additive;
                    const bool vehicleLamp = EffectNamed(shader, "gta_vehicle_lightsemissive", true);
                    // Lens colour uses texture coverage. Vertex alpha selects
                    // dimmerSet and is never itself a coverage multiplier.
                    if (vehicleLamp) additiveBlend = Protocol::Additive;
                    const bool emissive = signal || additiveBlend || nightEmission || EffectNamed(shader, "gta_emissive", true) ||
                        EffectNamed(shader, "gta_glass_emissive", true);
                    // Keep vehicle lens meshes in the opaque world TLAS as well as the emissive
                    // TLAS so unlit headlight/taillight reflectors still render their lens textures.
                    const bool lightLayer = emissive && (forward || strong || additiveBlend) && !reflectiveFixture && !vehicleLamp;
                    const bool pedPropForward = (selection == DrawableMeshes::PedProp || selection == DrawableMeshes::Ped) &&
                        forward && !opaqueFixture;
                    if (selection == DrawableMeshes::Storefronts && !storefront && !lightLayer)
                        continue;
                    if (forward && !badge && !storefront && !keepFixture && !emissive && !overlay && !pedPropForward &&
                        !(MaterialFamily(shader, 0, true) & (Protocol::InstanceFlags::ThinGlass | Protocol::InstanceFlags::Hair)))
                    {
                        ++skipped;
                        continue;
                    }
                    result.push_back({ geometry, shader, badge || bucket == 2 || bucket == 3 || pedPropForward || (emissive && !reflectiveFixture),
                        (bucket == 2 || overlay) && !lightLayer, storefront, emissive, nightEmission, lightLayer, additiveBlend, signal, bone });
                }
            }
            if (!distantVehicle || !result.empty()) break;
        }
        return result;
    }

    struct Stats
    {
        SceneSkin::MeshUsage copied;
        size_t triangles = 0;
        uint32_t buildings = 0, objects = 0, vehicles = 0, peds = 0, unloaded = 0, lodParents = 0;
        uint32_t buildingsReplacedByLod = 0;
        uint32_t pedMeshDeferred = 0, poseDeferred = 0, invalidPoses = 0, attachmentCount = 0;
        std::array<uint32_t, 6> meshes{};
        std::bitset<ModelCount> incompleteModels;
    };

    uintptr_t DictionaryEntry(uintptr_t store, int32_t index)
    {
        if (!store || index < 0)
            return 0;
        const auto pool = Read<uintptr_t>(store);
        if (!pool)
            return 0;
        struct { uintptr_t storage, flags; int32_t size, stride; } hdr{};
        if (!Copy(&hdr, pool, sizeof(hdr)) || !hdr.storage || !hdr.flags ||
            index >= hdr.size || hdr.stride < 4 || hdr.stride > 0x1000)
            return 0;
        if (Read<uint8_t>(hdr.flags + index) & 0x80u)
            return 0;
        return hdr.storage + size_t(index) * size_t(hdr.stride);
    }

    uintptr_t LookupDwd(int32_t dwdIndex)
    {
        const auto entry = DictionaryEntry(pDwdStoreGlobal, dwdIndex);
        return entry ? Read<uintptr_t>(entry) : 0;
    }

    // pgDictionary<rmcDrawable>::Lookup (CE 0x451c20): binary search sorted hashes at +0x10 (count uint16 at +0x14),
    // return parallel entry from +0x18, walking parent dictionary chain at +0x08.
    uintptr_t LookupInDictionary(uintptr_t dict, uint32_t hash)
    {
        for (int depth = 0; depth < 8 && dict > 0x10000; ++depth)
        {
            const auto count = Read<uint16_t>(dict + 0x14);
            const auto hashes = Read<uintptr_t>(dict + 0x10);
            const auto entries = Read<uintptr_t>(dict + 0x18);
            if (count && hashes > 0x10000 && entries > 0x10000)
            {
                int32_t lo = 0, hi = int32_t(count) - 1;
                while (lo <= hi)
                {
                    const int32_t mid = (lo + hi) >> 1;
                    const uint32_t v = Read<uint32_t>(hashes + size_t(mid) * 4);
                    if (v == hash)
                        return Read<uintptr_t>(entries + size_t(mid) * sizeof(uintptr_t));
                    if (hash < v)
                        hi = mid - 1;
                    else
                        lo = mid + 1;
                }
            }
            dict = Read<uintptr_t>(dict + 8);
        }
        return 0;
    }

    uintptr_t ReadDrawable(uint16_t model)
    {
        __try
        {
            return EntityClass::ModelDrawable(model);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return 0;
        }
    }

    // Raster uses the same material rules even with the DXR helper disabled.
    // Scope texture identities to the current model and validate s0 at draw time.
    struct RasterMaterials
    {
        uintptr_t group = 0;
        uint32_t frame = 0;
        std::vector<std::pair<uintptr_t, uint32_t>> bindings;
    };
    std::unordered_map<uint16_t, RasterMaterials> rasterModels;
    const RasterMaterials* rasterCurrent = nullptr;
    uint32_t rasterBound = 0;

    void BeginRasterModel(EntityClass::Kind)
    {
        rasterCurrent = nullptr;
        const auto* target = RenderSkip::CurrentTarget();
        uint16_t model{};
        const float* place{};
        if (!target || std::strcmp(target, "_DEFERRED_GBUFFER_0_") || !EntityClass::CurrentModel(model, place)) return;
        const auto drawable = ReadDrawable(model);
        const auto group = drawable ? Read<uintptr_t>(drawable + 8) : 0;
        if (!group) return;
        auto& entry = rasterModels[model];
        const uint32_t frame = FrameHistory::Frame();
        if (entry.group != group || frame - entry.frame >= 60u)
        {
            entry.group = group;
            entry.frame = frame;
            entry.bindings.clear();
            const auto shaders = Read<uintptr_t>(group + 8);
            const auto count = Read<uint16_t>(group + 12);
            for (unsigned i = 0; shaders && count <= 512 && i < count; ++i)
            {
                const auto shader = Read<uintptr_t>(shaders + i * sizeof(uintptr_t));
                if (!shader) continue;
                Mesh material{};
                FindMaterialTextures(shader, material);
                const auto rule = MaterialRule(material.grcTexture, shader);
                if (!rule.pbr) continue;
                entry.bindings.emplace_back(material.grcTexture, rule.pbr);
            }
        }
        if (!entry.bindings.empty()) rasterCurrent = &entry;
    }

    // Expose each slice as a wrapping managed texture on D3D9. Save the
    // real device binding across the entity without touching RAGE's cache.
    struct AtlasSampler
    {
        IDirect3DTexture9* slices[SurfaceAtlas::Count]{};
        bool failed[SurfaceAtlas::Count]{};
        IDirect3DBaseTexture9* previous = nullptr;
        bool active = false, samplerSaved = false;
        std::vector<uint32_t> pixels;
        static constexpr DWORD stage = 13;
        static constexpr D3DSAMPLERSTATETYPE states[] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV,
            D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE, D3DSAMP_MAXMIPLEVEL, D3DSAMP_MIPMAPLODBIAS };
        DWORD saved[std::size(states)]{};

        IDirect3DTexture9* Get(IDirect3DDevice9* real, unsigned index)
        {
            using namespace SurfaceAtlas;
            if (slices[index] || failed[index]) return slices[index];
            failed[index] = true;
            if (pixels.empty()) return nullptr;
            IDirect3DTexture9* texture = nullptr;
            if (FAILED(real->CreateTexture(Side,Side,Levels,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,&texture,nullptr))) return nullptr;
            unsigned offset = index * SliceWords;
            for (unsigned level = 0; level < Levels; ++level)
            {
                D3DLOCKED_RECT lock{};
                if (FAILED(texture->LockRect(level,&lock,nullptr,0)))
                {
                    texture->Release();
                    return nullptr;
                }
                const unsigned n = Side >> level;
                for (unsigned y = 0; y < n; ++y)
                    std::memcpy(static_cast<uint8_t*>(lock.pBits)+y*lock.Pitch, pixels.data()+offset+y*n, n*4);
                texture->UnlockRect(level);
                offset += n*n;
            }
            return slices[index] = texture;
        }

        bool Bind(IDirect3DDevice9* real, unsigned id)
        {
            auto* texture = id && id <= SurfaceAtlas::Count ? Get(real,id-1) : nullptr;
            if (texture && !samplerSaved)
            {
                for (size_t i = 0; i < std::size(states); ++i)
                    if (FAILED(real->GetSamplerState(stage,states[i],&saved[i]))) return false;
                constexpr DWORD values[] = {D3DTADDRESS_WRAP,D3DTADDRESS_WRAP,D3DTEXF_LINEAR,D3DTEXF_LINEAR,D3DTEXF_LINEAR,0,0,0};
                for (size_t i = 0; i < std::size(states); ++i)
                    real->SetSamplerState(stage,states[i],values[i]);
                samplerSaved = true;
            }
            if (texture && !active)
            {
                if (FAILED(real->GetTexture(stage,&previous))) return false;
                active = true;
            }
            if (texture && SUCCEEDED(real->SetTexture(stage,texture))) return true;
            if (active)
            {
                real->SetTexture(stage,previous);
                if (previous) previous->Release();
                previous = nullptr;
                active = false;
            }
            return false;
        }

        void EndPass()
        {
            if (!samplerSaved) return;
            if (auto* real = DrawCapture::Real())
            {
                Bind(real,0);
                for (size_t i = 0; i < std::size(states); ++i)
                    real->SetSamplerState(stage,states[i],saved[i]);
            }
            samplerSaved = false;
        }

        void Reset()
        {
            if (previous) previous->Release();
            previous = nullptr;
            for (auto*& tex : slices)
            {
                if (tex) tex->Release();
                tex = nullptr;
            }
            std::fill_n(failed,SurfaceAtlas::Count,false);
            active = samplerSaved = false;
        }
    } atlasSampler;

    void BindRasterMaterial(IDirect3DDevice9* real, uint32_t packed)
    {
        if (!real || packed == rasterBound) return;
        const unsigned id = (packed >> 24) & 127u;
        if (id || (rasterBound >> 24))
        {
            float detail[4]{};
            if (atlasSampler.Bind(real,id))
            {
                detail[0] = 4.f;
                if (packed >> 31) std::copy_n(SurfaceAtlas::Profiles[id-1].debug,3,detail+1);
            }
            real->SetPixelShaderConstantF(148,detail,1);
        }
        const auto channel = [packed](unsigned shift) { return (float((packed >> shift) & 255u) - 1.f) / 254.f; };
        const float rough = channel(0);
        const float alpha = (std::max)(rough * rough, 0.004f);
        // Deferred lighting decodes its exponent as 512 * gloss^2.
        const float gloss = rough < 0.f ? -1.f : std::sqrt(std::clamp(
            (2.f / (alpha * alpha) - 2.f) / 512.f, 0.f, 1.f));
        const float f0 = channel(16);
        const float params[4] = { f0 < 0.f ? -1.f : (std::min)(1.f, 2.f * f0), gloss,
            id ? 0.f : (std::max)(0.f, channel(8)), packed ? -1.f : 0.f };
        if (SUCCEEDED(real->SetPixelShaderConstantF(151, params, 1))) rasterBound = packed;
    }

    void ObserveRasterMaterial(IDirect3DDevice9* device, D3DPRIMITIVETYPE, UINT)
    {
        if (!rasterCurrent) return;
        auto* real = RageDirect3DDevice9::RealDevice(device);
        IDirect3DBaseTexture9* base = nullptr;
        uint32_t packed = 0;
        if (real && SUCCEEDED(real->GetTexture(0, &base)) && base)
        {
            for (const auto& [texture, value] : rasterCurrent->bindings)
                if (Read<uintptr_t>(texture + 0x18) == reinterpret_cast<uintptr_t>(base))
                {
                    packed = value;
                    break;
                }
            base->Release();
        }
        BindRasterMaterial(real, packed);
    }

    void EndRasterModel(EntityClass::Kind)
    {
        if (rasterBound) BindRasterMaterial(DrawCapture::Real(), 0);
        rasterCurrent = nullptr;
    }

    struct WheelBone
    {
        uint16_t boneIndex = 0;
        bool front = true;
        bool right = false;
    };
    struct ModelWheelInfo
    {
        bool resolved = false;
        float radiusFront = 0.36f;
        float radiusRear = 0.36f;
        float widthFront = 0.25f;
        float widthRear = 0.25f;
        std::vector<WheelBone> bones;
    };
    std::unordered_map<uint16_t, ModelWheelInfo> wheelCache;
    std::shared_ptr<const Mesh> sharedWheelMesh;

    // Shared 16-segment unit wheel cylinder (axle along X in [-0.5, 0.5], radius 1 in YZ)
    // used only while native wheel geometry is unavailable.
    std::shared_ptr<const Mesh> GetFallbackWheelMesh()
    {
        if (sharedWheelMesh)
            return sharedWheelMesh;
        auto mesh = std::make_shared<Mesh>();
        constexpr uint32_t kSegs = 16;
        constexpr float kPi2 = 6.28318530718f;
        mesh->positions.reserve(kSegs * 2 + 2);
        // 0..kSegs-1: left rim (-0.5), kSegs..2*kSegs-1: right rim (+0.5), 2*kSegs: left center, 2*kSegs+1: right center
        for (uint32_t i = 0; i < kSegs; ++i)
        {
            const float a = kPi2 * float(i) / float(kSegs);
            const float c = std::cos(a), s = std::sin(a);
            mesh->positions.push_back({ -0.5f, c, s });
        }
        for (uint32_t i = 0; i < kSegs; ++i)
        {
            const float a = kPi2 * float(i) / float(kSegs);
            const float c = std::cos(a), s = std::sin(a);
            mesh->positions.push_back({ 0.5f, c, s });
        }
        const uint32_t leftCenter = kSegs * 2;
        const uint32_t rightCenter = kSegs * 2 + 1;
        mesh->positions.push_back({ -0.5f, 0.0f, 0.0f });
        mesh->positions.push_back({ 0.5f, 0.0f, 0.0f });
        mesh->indices.reserve(kSegs * 12);
        for (uint32_t i = 0; i < kSegs; ++i)
        {
            const uint32_t n = (i + 1) % kSegs;
            // Tread quad (2 triangles)
            mesh->indices.push_back(i);
            mesh->indices.push_back(kSegs + i);
            mesh->indices.push_back(kSegs + n);
            mesh->indices.push_back(i);
            mesh->indices.push_back(kSegs + n);
            mesh->indices.push_back(n);
            // Left cap (-X)
            mesh->indices.push_back(leftCenter);
            mesh->indices.push_back(n);
            mesh->indices.push_back(i);
            // Right cap (+X)
            mesh->indices.push_back(rightCenter);
            mesh->indices.push_back(kSegs + i);
            mesh->indices.push_back(kSegs + n);
        }
        mesh->albedoRgb8 = 0x00262626u; // dark tire rubber
        mesh->id = ++nextMeshId;
        sharedWheelMesh = std::move(mesh);
        return sharedWheelMesh;
    }

    const ModelWheelInfo& ResolveVehicleWheels(uint16_t modelIndex, uintptr_t modelInfo, uintptr_t skeleton)
    {
        auto& info = wheelCache[modelIndex];
        if (info.resolved)
            return info;
        if (!modelInfo || !skeleton)
            return info;
        auto clampDim = [](float v, float lo, float hi, float def) {
            return (std::isfinite(v) && v >= lo && v <= hi) ? v : def;
        };
        info.radiusFront = clampDim(Read<float>(modelInfo + 0x74), 0.16f, 1.25f, 0.36f);
        info.radiusRear = clampDim(Read<float>(modelInfo + 0x78), 0.16f, 1.25f, info.radiusFront);
        info.widthFront = clampDim(Read<float>(modelInfo + 0x7C), 0.08f, 0.70f, 0.25f);
        info.widthRear = clampDim(Read<float>(modelInfo + 0x80), 0.08f, 0.70f, info.widthFront);
        const auto skelData = Read<uintptr_t>(skeleton + 0x04);
        if (!skelData)
            return info;
        const auto boneData = Read<uintptr_t>(skelData + 0x00);
        const auto boneCount = Read<uint16_t>(skelData + 0x14);
        if (!boneData || !boneCount || boneCount > 192)
            return info;
        info.resolved = true;
        for (uint16_t b = 0; b < boneCount; ++b)
        {
            const auto namePtr = Read<uintptr_t>(boneData + size_t(b) * 0xE0);
            if (!namePtr)
                continue;
            char name[16]{};
            if (!Copy(name, namePtr, sizeof(name) - 1))
                continue;
            if (std::strncmp(name, "wheel_", 6) == 0)
            {
                const bool isFront = (name[6] == 'f' || name[7] == 'f');
                info.bones.push_back({ b, isFront, name[6] == 'r' });
            }
        }
        return info;
    }

    uint32_t PackVehicleColor(const float (&rgb)[3])
    {
        for (float c : rgb)
            if (!std::isfinite(c) || c < -0.05f || c > 2.0f)
                return 0;
        const uint32_t r = static_cast<uint32_t>(std::clamp(rgb[0], 0.03f, 1.0f) * 255.0f + 0.5f);
        const uint32_t g = static_cast<uint32_t>(std::clamp(rgb[1], 0.03f, 1.0f) * 255.0f + 0.5f);
        const uint32_t b = static_cast<uint32_t>(std::clamp(rgb[2], 0.03f, 1.0f) * 255.0f + 0.5f);
        return (b << 16) | (g << 8) | r;
    }

    struct VehiclePaint
    {
        struct Binding { uint32_t shader, parameter, channel, shaderIndex; };
        std::vector<Binding> bindings;
        uint32_t colors[6]{};

        uint32_t Resolve(const Mesh& mesh) const
        {
            if (mesh.paintShader)
                for (const auto& b : bindings)
                    if (b.shader == mesh.paintShader && b.parameter == mesh.paintParameter &&
                        b.channel < std::size(colors) && colors[b.channel])
                        return colors[b.channel];
            if (mesh.paintShader && (mesh.surface & Protocol::SurfaceFlags::Tint)) return mesh.tint;
            return colors[0];
        }
    };

    void ReadVehicleShader(uintptr_t vehicle, uint16_t model, Snapshot& snapshot, bool ce, VehiclePaint& paint)
    {
        paint.bindings.clear();
        paint.colors[0] = 0;
        const auto drawHandler = Read<uintptr_t>(vehicle + 0x34);
        if (!drawHandler)
            return;
        const auto shaderEffect = Read<uintptr_t>(drawHandler + 0x04);
        if (!shaderEffect)
            return;
        // CE keeps the 15 scalars used for VS c208..c222 packed at +0x90.
        // Copy them on the game thread, including cars culled from the main view.
        // Never retain an effect pointer across vehicle destruction or pool reuse.
        if (ce)
        {
            VehicleDimmers sample{vehicle, model, {}};
            if (Copy(sample.channels.data(), shaderEffect + 0x90, sizeof(sample.channels)) &&
                std::ranges::all_of(sample.channels, [](float v) { return v >= 0.f && v <= 255.f; }))
                snapshot.dimmers.push_back(sample);
        }
        // CE 0xD25BF0 sets each shader parameter from effect + 16*(channel+1).
        // The same mesh can be shared by vehicles with different palettes.
        struct Color { float rgb[3]; uint32_t owner; } palette[6];
        if (!Copy(palette, shaderEffect + 0x10, ce ? sizeof(palette) : sizeof(Color))) return;
        paint.colors[0] = PackVehicleColor(palette[0].rgb);
        if (!ce) return;
        const auto count = Read<uint8_t>(shaderEffect + 0xe2);
        const auto size = Read<uint16_t>(shaderEffect + 0xe0);
        const size_t bytes = count * sizeof(VehiclePaint::Binding);
        if (!count || 0x120 + bytes > size) return;
        paint.bindings.resize(count);
        if (!Copy(paint.bindings.data(), shaderEffect + 0x120, bytes))
        {
            paint.bindings.clear();
            return;
        }
        for (size_t i = 1; i < std::size(palette); ++i)
            paint.colors[i] = PackVehicleColor(palette[i].rgb);
    }

    std::vector<std::shared_ptr<const Mesh>> ReadMeshes(uintptr_t drawable, uint16_t model, uint64_t now, Stats& stats,
        bool allowSkinned, DrawableMeshes selection = DrawableMeshes::World, bool includeOpaqueFragment = false,
        const std::array<float, 12>* fragmentTransform = nullptr, bool animatedBuilding = false, bool distantVehicle = false, bool object = false)
    {
        std::vector<std::shared_ptr<const Mesh>> meshes;
        if (!drawable)
            return meshes;
        for (const auto& dg : ReadDrawableGeometries(drawable, model, stats.meshes[size_t(MeshStatus::Shader)],
            selection, includeOpaqueFragment, animatedBuilding, distantVehicle))
        {
            MeshSource source{};
            source.model = model;
            source.buildingBone = dg.buildingBone;
            if (fragmentTransform)
            {
                source.hasFragmentTransform = true;
                source.fragmentTransform = *fragmentTransform;
            }
            source.cutout = dg.cutout;
            source.decal = dg.decal;
            source.storefront = dg.storefront;
            source.emissive = dg.emissive;
            source.vehicleLamp = dg.emissive && allowSkinned && EffectNamed(dg.shader, "gta_vehicle_lightsemissive", true);
            source.emissiveNight = dg.emissiveNight;
            source.emissiveOnly = dg.emissiveOnly;
            source.additiveBlend = dg.additiveBlend;
            source.trafficSignal = dg.trafficSignal;
            source.groundOnly = selection == DrawableMeshes::GroundAndStorefronts && !dg.storefront && !dg.emissiveOnly;
            auto status = GetMeshSource(dg.geometry, dg.shader, source, allowSkinned, object);
            if (status == MeshStatus::Ready)
            {
                // Streaming can reuse a map address with different contents.
                // Cache and decode the same snapshot, including on a cache hit.
                uint16_t remap[SceneSkin::MaxBones];
                std::span<const uint16_t> boneMap;
                if (source.hasSkinning && source.boneMapCount)
                {
                    if (source.boneMap <= 0x10000 || source.boneMapCount > SceneSkin::MaxBones ||
                        !Copy(remap, source.boneMap, source.boneMapCount * sizeof(uint16_t)))
                        source.hasSkinning = false; // rigid until the palette is readable
                    else
                    {
                        boneMap = { remap, source.boneMapCount };
                        uint32_t hash = 2166136261u;
                        for (auto bone : boneMap) hash = (hash ^ bone) * 16777619u;
                        source.boneMapHash = hash;
                    }
                }
                if (source.rigidObjectRoot)
                {
                    // Check the drawable before looking up the mesh. A
                    // streamed replacement can change its skeleton in place.
                    const auto skeleton = Read<uintptr_t>(drawable + 0x0c);
                    const auto matrices = skeleton ? Read<uintptr_t>(skeleton + 0x10) : 0;
                    float bind[4][4]{};
                    if (!matrices || !Copy(bind,matrices,sizeof(bind)) ||
                        !SceneSkin::RigidObjectRoot(Read<uint16_t>(skeleton + 0x14),boneMap,bind))
                    {
                        ++stats.meshes[size_t(MeshStatus::Layout)];
                        continue;
                    }
                }
                if (source.storefront)
                    source.uvType = 0;
                source.damageWeights = source.hasSkinning && source.uvType && !source.emissive && !source.decal &&
                    (EffectNamed(source.shader,"gta_ped",true) || EffectNamed(source.shader,"gta_ped_skin",true) ||
                     EffectNamed(source.shader,"gta_ped_reflect",true) || EffectNamed(source.shader,"gta_ped_skin_blendshape",true));
                // Hash a bounded snapshot of POSITION1. Use that same snapshot for copying
                // so a live morph update cannot put a different pose under this key.
                std::vector<std::array<float,3>> morph;
                if (source.morphOffset && source.hasSkinning && source.vertexCount <= 8192 &&
                    EffectNamed(source.shader,"gta_ped_skin_blendshape",true))
                {
                    uint32_t hash = 2166136261u;
                    morph.resize(source.vertexCount);
                    for (size_t i = 0; i < morph.size(); ++i)
                    {
                        const auto offset = uint64_t(source.vertices) + i * uint64_t(source.stride) + source.morphOffset;
                        if (offset > UINTPTR_MAX - 12 || !Copy(morph[i].data(),uintptr_t(offset),12) ||
                            !std::ranges::all_of(morph[i],[](float v){ return std::abs(v) <= 0.25f; }))
                        {
                            morph.clear();
                            break;
                        }
                        for (float v : morph[i]) hash = (hash ^ std::bit_cast<uint32_t>(v)) * 16777619u;
                    }
                    if (!morph.empty()) source.morphHash = hash | 1u;
                }
                // The bind stream is sent once. Subsequent poses carry only the palette.
                // Leave room for the first pose. Dented rigid meshes also need
                // the protocol's placeholder weight stream. Prefer the mesh if
                // the optional normals would overflow an empty packet.
                const size_t poseReserve = source.hasSkinning ? 192u * sizeof(SkinMatrix) :
                    allowSkinned ? 8u * sizeof(SkinMatrix) + source.vertexCount * sizeof(SkinVertex) : 0u;
                if (!vertexNormals || (source.hasSkinning && !dynamicNormals) ||
                    source.decal || source.emissive || source.Bytes() + poseReserve > CopyBudget)
                    source.captureNormals = false;
                const bool actor = selection == DrawableMeshes::Ped;
                const auto bytes = source.Bytes();
                const auto entry = cache.find(source);
                if (entry != cache.end())
                {
                    entry->second.lastUsed = now;
                    if (!entry->second.mesh)
                        continue;
                    meshes.push_back(entry->second.mesh);
                }
                else if (bytes > CopyBudget || !stats.copied.Fits(bytes, actor, CopyBudget, PedCopyReserve) ||
                    !cacheUsage.Fits(bytes, actor, CacheBudget, PedCacheReserve))
                {
                    if (actor) ++stats.pedMeshDeferred;
                    status = MeshStatus::Budget;
                }
                else
                {
                    stats.copied.Add(bytes, actor);
                    bool groundFilteredOut = false;
                    if (auto mesh = CopyMesh(source, groundFilteredOut, morph, boneMap))
                    {
                        cache.emplace(source, CachedMesh{ mesh, now, actor });
                        cacheUsage.Add(bytes, actor);
                        meshes.push_back(std::move(mesh));
                    }
                    else if (groundFilteredOut)
                    {
                        cache.emplace(source, CachedMesh{ nullptr, now });
                        continue;
                    }
                    else
                        status = MeshStatus::Invalid;
                }
            }
            if (status == MeshStatus::Budget && model < ModelCount) stats.incompleteModels.set(model);
            ++stats.meshes[size_t(status)];
        }
        return meshes;
    }

    struct WheelParts
    {
        WheelBone bone;
        std::vector<std::shared_ptr<const Mesh>> meshes;
    };
    using WheelModels = std::unordered_map<uint16_t, std::vector<WheelParts>>;

    struct VehiclePose
    {
        uintptr_t skeleton, worldMatrices;
        uint32_t boneCount;
        float root[4][4];
    };

    bool ReadVehiclePose(uintptr_t vehicle, VehiclePose& pose)
    {
        // CVehicle +0xDC4 -> fragInst, +0x64 -> fragCacheEntry, +0x160 -> crSkeleton
        const auto frag = Read<uintptr_t>(vehicle + 0xDC4);
        const auto entry = frag ? Read<uintptr_t>(frag + 0x64) : 0;
        pose.skeleton = entry ? Read<uintptr_t>(entry + 0x160) : 0;
        if (!pose.skeleton) return false;
        pose.worldMatrices = Read<uintptr_t>(pose.skeleton + 0x14);
        pose.boneCount = Read<uint32_t>(pose.skeleton + 0x10);
        auto& root = pose.root;
        if (!pose.worldMatrices || !pose.boneCount || pose.boneCount > 192 ||
            !Copy(root, pose.worldMatrices, sizeof(root))) return false;
        for (int i = 0; i < 3; ++i)
        {
            if (!std::isfinite(root[3][i])) return false;
            for (int j = i; j < 3; ++j)
            {
                float dot = 0.f;
                for (int k = 0; k < 3; ++k) dot += root[i][k] * root[j][k];
                if (!std::isfinite(dot) || std::abs(dot - (i == j ? 1.f : 0.f)) > 0.001f) return false;
            }
        }
        return true;
    }

    uintptr_t SeatedVehicle(uintptr_t entity)
    {
        auto* peds = CPed::GetPedPool();
        if (!peds) return 0;
        const Ped ped = peds->GetIndex(reinterpret_cast<void*>(entity));
        if (!ped || !Natives::IsCharSittingInAnyCar(ped)) return 0;
        Vehicle car = 0;
        Natives::GetCarCharIsUsing(ped, &car);
        auto* vehicles = CVehicle::GetCheckedVehiclePool();
        return car && vehicles ? reinterpret_cast<uintptr_t>(vehicles->GetAt(car)) : 0;
    }

    // The ped and the seat bone share the sampled chassis frame, which can
    // lag the entity. Carry the entire animated pose into the TLAS chassis
    // frame once per occupant, preserving local lean and steering motion.
    void AttachOccupant(Placement& placement, const Placement& chassis, const VehiclePose& pose)
    {
        const auto& root = pose.root;
        float offset[3]{};
        float distance2 = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            offset[i] = placement.rows[i][3] - root[3][i];
            const float delta = chassis.rows[i][3] - root[3][i];
            distance2 += delta * delta;
        }
        // A streamed-out skeleton or teleport may leave an unrelated old root.
        if (distance2 > 4.f * 4.f) return;
        for (int r = 0; r < 3; ++r)
        {
            placement.rows[r][3] = chassis.rows[r][3];
            for (int c = 0; c < 3; ++c)
            {
                const float rotation = chassis.rows[r][0] * root[0][c] +
                    chassis.rows[r][1] * root[1][c] + chassis.rows[r][2] * root[2][c];
                placement.rows[r][c] = rotation;
                placement.rows[r][3] += rotation * offset[c];
            }
        }
    }

    struct FragmentChildren
    {
        uintptr_t list;
        uint32_t count;
    };

    FragmentChildren ReadFragmentChildren(uintptr_t frag)
    {
        // CE 0x8DE360 indexes the array at +0xD4 and 0x8DE408 tests
        // +0x1F3. The preceding byte counts groups, which can each own
        // several children mapped to the same skeleton bone.
        if (frag <= 0x10000) return {};
        const auto list = Read<uintptr_t>(frag + 0xD4);
        const auto count = Read<uint8_t>(frag + 0x1F3);
        if (list <= 0x10000 || !count || count > 128) return {};
        return {list,count};
    }

    void AddVehicleWheels(uint32_t flats, const VehiclePaint& paint, uintptr_t vehicle, uint16_t modelIndex, uintptr_t modelInfo, const Placement& vehPlacement,
        Snapshot& snapshot, Stats& stats, uint64_t now, float distanceSquared, WheelModels& models)
    {
        VehiclePose pose{};
        if (!ReadVehiclePose(vehicle, pose)) return;
        const auto& [skeleton, worldMatrices, boneCount, root] = pose;
        const auto& wheelInfo = ResolveVehicleWheels(modelIndex, modelInfo, skeleton);
        if (wheelInfo.bones.empty()) return;
        // World matrices include intermediate bones such as motorcycle forks.
        // Resolve once per model per snapshot so streamed drawables never outlive their fragment.
        auto [entry, first] = models.try_emplace(modelIndex);
        auto& parts = entry->second;
        if (first && modelInfo)
        {
            const auto frag = Read<uintptr_t>(modelInfo + 8);
            const auto [children,count] = ReadFragmentChildren(frag);
            for (uint32_t i = 0; i < count; ++i)
            {
                const auto child = Read<uintptr_t>(children + i * sizeof(uintptr_t));
                uint16_t index{};
                if (!child || !Copy(&index, child + 0x0E, sizeof(index))) continue;
                const auto bone = std::ranges::find(wheelInfo.bones, index, &WheelBone::boneIndex);
                if (bone == wheelInfo.bones.end()) continue;
                const auto drawable = Read<uintptr_t>(child + 0x90);
                auto meshes = ReadMeshes(drawable, modelIndex, now, stats, true);
                if (!meshes.empty()) parts.push_back({*bone, std::move(meshes)});
            }
        }
        for (const auto& wb : wheelInfo.bones)
        {
            if (wb.boneIndex >= boneCount || snapshot.instances.size() == Protocol::MaxInstances)
                continue;
            float bm[4][4]{};
            if (!Copy(bm, worldMatrices + size_t(wb.boneIndex) * sizeof(bm), sizeof(bm)))
                continue;
            // A car often shares wheel_lf across all four corners. Bikes can have two
            // different rims. The world matrix already turns the right wheels around.
            auto part = std::ranges::find_if(parts, [&](const auto& p) { return p.bone.boneIndex == wb.boneIndex; });
            if (part == parts.end())
                part = std::ranges::find_if(parts, [&](const auto& p) { return p.bone.front == wb.front; });
            if (part == parts.end()) part = parts.begin();
            const bool native = part != parts.end();
            const float width = wb.front ? wheelInfo.widthFront : wheelInfo.widthRear;
            const float radius = wb.front ? wheelInfo.radiusFront : wheelInfo.radiusRear;
            // Native vertices are already in metres. Only adjust for a shared axle mesh.
            const float w = native ? width / (part->bone.front ? wheelInfo.widthFront : wheelInfo.widthRear) : width;
            const bool flat = (flats & (1u << ((wb.front ? 0u : 4u) + uint32_t(wb.right)))) != 0;
            const float r = radius * (flat ? 0.78f : 1.f) /
                (native ? (part->bone.front ? wheelInfo.radiusFront : wheelInfo.radiusRear) : 1.f);
            float b34[3][4];
            bool ok = true;
            for (int row = 0; row < 3 && ok; ++row)
            {
                for (int col = 0; col < 4; ++col)
                {
                    float local = 0.f;
                    for (int k = 0; k < 3; ++k)
                        local += (bm[col][k] - (col == 3 ? root[3][k] : 0.f)) * root[row][k];
                    b34[row][col] = local * (col == 0 ? w : col == 3 ? 1.f : r);
                    if (!std::isfinite(b34[row][col]))
                        ok = false;
                }
            }
            if (!ok)
                continue;
            // Reject collapsed/uninitialized wheel bones at origin
            const float distance2 = b34[0][3]*b34[0][3] + b34[1][3]*b34[1][3] + b34[2][3]*b34[2][3];
            if (distance2 < 0.04f || distance2 > 40.f * 40.f)
                continue;
            const auto append = [&](const std::shared_ptr<const Mesh>& wheelMesh)
            {
                if (snapshot.instances.size() >= Protocol::MaxInstances) return;
                auto& inst = snapshot.instances.emplace_back();
                inst.modelIndex = modelIndex;
                inst.owner = vehicle;
                inst.part = wb.boneIndex + 1u;
                inst.mesh = wheelMesh;
                if (wheelMesh->paintShader) inst.colorRgb8 = paint.Resolve(*wheelMesh);
                inst.detailedTexture = distanceSquared <= DetailedTextureRadiusSquared;
                inst.closeTexture = distanceSquared <= CloseTextureRadiusSquared;
                inst.flags = Protocol::InstanceFlags::Vehicle;
                for (int row = 0; row < 3; ++row)
                {
                    for (int col = 0; col < 4; ++col)
                    {
                        float sum = vehPlacement.rows[row][0] * b34[0][col] +
                                    vehPlacement.rows[row][1] * b34[1][col] +
                                    vehPlacement.rows[row][2] * b34[2][col];
                        if (col == 3)
                            sum += vehPlacement.rows[row][3];
                        inst.objectToWorld[row][col] = sum;
                    }
                }
                stats.triangles += wheelMesh->indices.size() / 3;
            };
            if (native)
            {
                for (const auto& mesh : part->meshes) append(mesh);
            }
            else append(GetFallbackWheelMesh());
        }
    }

    // Compose local bind matrices up the parent chain to obtain model space.
    bool BoneBindTransform(uintptr_t skeleton, uint16_t index, std::array<float, 12>& result)
    {
        const auto bones = Read<uintptr_t>(skeleton);
        const auto matrices = Read<uintptr_t>(skeleton + 0x10);
        const auto count = Read<uint16_t>(skeleton + 0x14);
        if (bones <= 0x10000 || matrices <= 0x10000 || !count || count > 192 || index >= count)
            return false;
        result = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
        for (unsigned depth = 0; depth < count; ++depth)
        {
            float local[4][4]{};
            if (!Copy(local, matrices + size_t(index) * 0x40, sizeof(local)))
                return false;
            std::array<float, 12> composed{};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 3; ++c)
                {
                    composed[r * 3 + c] = result[r * 3] * local[0][c] + result[r * 3 + 1] * local[1][c] +
                        result[r * 3 + 2] * local[2][c] + (r == 3 ? local[3][c] : 0.0f);
                    if (!std::isfinite(composed[r * 3 + c]))
                        return false;
                }
            result = composed;
            uintptr_t parent{};
            if (!Copy(&parent, bones + size_t(index) * 0xE0 + 0x10, sizeof(parent)))
                return false;
            if (!parent)
                return true;
            if (parent < bones || (parent - bones) % 0xE0 || (parent - bones) / 0xE0 >= count)
                return false;
            index = static_cast<uint16_t>((parent - bones) / 0xE0);
        }
        return false;
    }

    bool FragmentBindTransform(uintptr_t skeleton, uintptr_t child, std::array<float, 12>& result)
    {
        // CE 0x8DE966 and 0x8DE565 sign-extend child+0x0E to index both the
        // matrix palette and crBoneData. CE 0x5F8B3E uses the byte at +0x0C
        // as a mask bit. Their order differs even on intact street fixtures.
        uint16_t index{};
        return Copy(&index, child + 0x0E, sizeof(index)) && BoneBindTransform(skeleton, index, result);
    }

    // CAnimatedBuilding uses rigid submodels. Its crSkeleton already includes
    // placement in each world matrix. Offscreen buildings may only have bind data.
    bool BuildingPartPlacement(const BuildingPart& part, CPool<void*>* pool, Placement& out)
    {
        const auto& inst = part.instance;
        if (!pool || part.handle < 0 || (part.handle >> 8) >= pool->m_nSize ||
            reinterpret_cast<uintptr_t>(pool->GetAt(part.handle)) != inst.owner ||
            Read<uint16_t>(inst.owner + 0x2e) != inst.modelIndex)
            return false;
        const auto bone = inst.mesh->buildingBone;
        const auto skeleton = Read<uintptr_t>(inst.owner + 0x100);
        const auto count = skeleton ? Read<uint32_t>(skeleton + 0x10) : 0;
        const auto matrices = bone < count && count <= 192 ? Read<uintptr_t>(skeleton + 0x14) : 0;
        float world[4][4];
        if (matrices && Copy(world, matrices + size_t(bone) * sizeof(world), sizeof(world)))
        {
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c)
                    out.rows[r][c] = world[c][r];
            if (ValidPlacement(out)) return true;
        }
        const auto drawable = ReadDrawable(inst.modelIndex);
        const auto data = drawable ? Read<uintptr_t>(drawable + 0xc) : 0;
        std::array<float, 12> bind{};
        if (!data || !BoneBindTransform(data, bone, bind)) return false;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
            {
                const auto& row = inst.objectToWorld[r];
                out.rows[r][c] = row[0]*bind[c*3] + row[1]*bind[c*3+1] + row[2]*bind[c*3+2] + (c == 3 ? row[3] : 0.f);
            }
        return ValidPlacement(out);
    }

    struct PedMesh
    {
        std::shared_ptr<const Mesh> mesh;
        uintptr_t diffuseTexture = 0; // resolved grcTexturePC* from CCustomShaderEffectPed +0x318[comp]
        bool playerHead = false;
    };

    std::vector<PedMesh> ReadPedMeshes(uintptr_t ped, bool isPlayer, uint16_t model, uintptr_t modelInfo,
        uint64_t now, Stats& stats)
    {
        std::vector<PedMesh> meshes;
        // CPlayerPed +0xE98 -> CPedStreamRenderGfx*, whose +0x00..+0x28 holds rmcDrawable*[11] (RenderPlayer CE 0xab7ea0)
        // and +0x58 holds CCustomShaderEffectPed* (+0x318 = grcTexture*[11] per-component diffuse textures, CE 0xac61c4).
        if (isPlayer)
        {
            const auto gfx = Read<uintptr_t>(ped + 0xE98);
            if (gfx > 0x10000 && gfx != 0xCDCDCDCDu)
            {
                const auto cse = Read<uintptr_t>(gfx + 0x58);
                for (uint32_t c = 0; c < 11; ++c)
                {
                    if (c == 3) // skipped in RenderPlayer (CE 0xab7eb6)
                        continue;
                    const auto compDrawable = Read<uintptr_t>(gfx + c * sizeof(uintptr_t));
                    if (compDrawable <= 0x10000)
                        continue;
                    const auto compTex = cse > 0x10000
                        ? ResolveGrcTexture(Read<uintptr_t>(cse + 0x318 + c * sizeof(uintptr_t))) : 0;
                    auto part = ReadMeshes(compDrawable, model, now, stats, true, DrawableMeshes::Ped);
                    const bool head = FirstPersonHeadComponent(c);
                    for (auto& m : part)
                        meshes.push_back({ std::move(m), compTex, head });
                }
            }
        }
        // Regular CPed: CPedModelInfo +0x78 -> dwdIndex (GetDwdIndex CE 0x9dc7f0) -> g_DwdStore -> pgDictionary<rmcDrawable>;
        // CPed +0x21C -> CPedDrawData*, whose +0x04..+0x2F holds uint32_t component drawable hashes[11] (RenderPed CE 0xab7be0).
        // Per-ped variation diffuse textures live in drawHandler (+0x34) -> CCustomShaderEffectPed (+0x04) -> +0x318[comp].
        if (meshes.empty() && modelInfo)
        {
            const auto dwdIndex = Read<int32_t>(modelInfo + 0x78);
            const auto dict = LookupDwd(dwdIndex);
            const auto drawData = Read<uintptr_t>(ped + 0x21C);
            const auto drawHandler = Read<uintptr_t>(ped + 0x34);
            const auto cse = drawHandler > 0x10000 ? Read<uintptr_t>(drawHandler + 0x04) : 0;
            if (dict > 0x10000 && drawData > 0x10000)
            {
                for (uint32_t c = 0; c < 11; ++c)
                {
                    const auto hash = Read<uint32_t>(drawData + 4 + c * 4);
                    if (!hash)
                        continue;
                    const auto compDrawable = LookupInDictionary(dict, hash);
                    if (compDrawable <= 0x10000)
                        continue;
                    const auto compTex = cse > 0x10000
                        ? ResolveGrcTexture(Read<uintptr_t>(cse + 0x318 + c * sizeof(uintptr_t))) : 0;
                    auto part = ReadMeshes(compDrawable, model, now, stats, true, DrawableMeshes::Ped);
                    const bool head = isPlayer && FirstPersonHeadComponent(c);
                    for (auto& m : part)
                        meshes.push_back({ std::move(m), compTex, head });
                }
            }
        }
        if (meshes.empty())
        {
            const auto drawable = ReadDrawable(model);
            if (!drawable)
                ++stats.unloaded;
            auto fallback = ReadMeshes(drawable, model, now, stats, true, DrawableMeshes::Ped);
            for (auto& m : fallback)
                meshes.push_back({ std::move(m), 0 });
        }
        return meshes;
    }

    uintptr_t SceneCEBase();

    // CDrawSLODPedDC (CE 0x8dd8b0 -> 0xab7ff0) resolves one rigid
    // drawable from a shared dictionary. Both globals may be unloaded.
    std::vector<PedMesh> ReadDistantPed(uint64_t now, Stats& stats)
    {
        const auto base = SceneCEBase();
        if (!base || !pDwdStoreGlobal) return {};
        const auto info = Read<uintptr_t>(base+0x110e0d8);
        const auto hash = Read<uint32_t>(base+0x110e1bc);
        if (!info || !hash) return {};
        const auto drawable = LookupInDictionary(LookupDwd(Read<int32_t>(info+0x78)),hash);
        if (!drawable) return {};
        std::vector<PedMesh> result;
        for (auto& m : ReadMeshes(drawable,UINT16_MAX,now,stats,false,DrawableMeshes::Ped))
            if (!m->decal && !m->emissive && !m->storefront)
                result.push_back({std::move(m),0});
        return result;
    }

    struct PedPose
    {
        uintptr_t worldMatrices = 0;
        uint32_t count = 0;
        float origin[3]{};
    };

    // CDrawPedPropsDC (CE 0x9e3194, 0xaba790) submits two rigid props
    // separately from the eleven skinned components, including on seated peds.
    void AddPedProps(const Candidate& ped, uintptr_t info, const PedPose& pose, const Placement& posed,
        Snapshot& snapshot, Stats& stats, uint64_t now, uint32_t contact, float waterZ)
    {
        const auto base = SceneCEBase();
        if (!base || !pDwdStoreGlobal) return;
        const auto data = Read<uintptr_t>(ped.entity + 0x21c);
        if (!info || data <= 0x10000 || !pose.count) return;
        struct Slot
        {
            uint32_t anchor, index, variation, drawable, texture, overrideAnchor, padding[2];
            float offset[4], rotation[4];
        };
        static_assert(sizeof(Slot) == 0x40);
        struct { Slot slots[2]; uint8_t flags; } props{};
        if (!Copy(&props, data + 0x80, sizeof(props)) || (props.flags & 4) ||
            (props.slots[0].index == UINT32_MAX && props.slots[1].index == UINT32_MAX)) return;

        // RenderPedProp (CE 0xaba6b0) uses model vtable +0x30, not the
        // clothing dictionary at +0x34. The matching TXD belongs to this DWD.
        int32_t dwd = -1;
        if (!Copy(&dwd, info + 0x70, sizeof(dwd))) return;
        const auto entry = DictionaryEntry(pDwdStoreGlobal, dwd);
        const auto anchors = Read<uintptr_t>(info + 0x12c);
        if (!entry || anchors <= 0x10000) return;
        const auto dict = Read<uintptr_t>(entry);
        int32_t txd = -1;
        const auto textures = Copy(&txd, entry + 0xc, sizeof(txd))
            ? DictionaryEntry(base + 0xd764c0, txd) : 0;
        for (const auto& slot : props.slots)
        {
            if (slot.index == UINT32_MAX) continue;
            const bool adjusted = slot.overrideAnchor != UINT32_MAX;
            const auto anchor = adjusted ? slot.overrideAnchor : slot.anchor;
            uint32_t bone{};
            if (anchor >= 11 || !Copy(&bone, anchors + 4 * anchor, sizeof(bone)) || bone >= pose.count) continue;
            float wm[4][4]{};
            if (!Copy(wm, pose.worldMatrices + bone * 0x40, sizeof(wm))) continue;
            // Keep the same origin and vehicle correction as the wearer's skin.
            Placement transform{};
            for (int r = 0; r < 3; ++r)
            {
                transform.rows[r][3] = posed.rows[r][3];
                for (int k = 0; k < 3; ++k)
                {
                    transform.rows[r][3] += posed.rows[r][k] * (wm[3][k] - pose.origin[k]);
                    for (int c = 0; c < 3; ++c)
                        transform.rows[r][c] += posed.rows[r][k] * wm[c][k];
                }
            }
            // CE 0xab9bc0 only applies the local quaternion and offset when
            // the game overrides the attachment point.
            if (adjusted)
            {
                const auto& [x,y,z,w] = slot.rotation;
                if (!(std::abs(x*x+y*y+z*z+w*w-1.f) < 0.01f)) continue;
                const auto original = transform;
                for (int r = 0; r < 3; ++r)
                {
                    const auto& a = original.rows[r];
                    auto& b = transform.rows[r];
                    b[0] = a[0]*(1-2*(y*y+z*z)) + a[1]*2*(x*y+w*z) + a[2]*2*(x*z-w*y);
                    b[1] = a[0]*2*(x*y-w*z) + a[1]*(1-2*(x*x+z*z)) + a[2]*2*(y*z+w*x);
                    b[2] = a[0]*2*(x*z+w*y) + a[1]*2*(y*z-w*x) + a[2]*(1-2*(x*x+y*y));
                    for (int c = 0; c < 3; ++c) b[3] += a[c] * slot.offset[c];
                }
            }
            if (!ValidPlacement(transform)) continue;
            const auto drawable = LookupInDictionary(dict, slot.drawable);
            if (!drawable) continue;
            const auto texture = textures ? LookupInDictionary(Read<uintptr_t>(textures), slot.texture) : 0;
            const auto diffuse = texture ? ResolveGrcTexture(texture) : 0;
            for (auto& mesh : ReadMeshes(drawable, ped.model, now, stats, false, DrawableMeshes::Ped, true))
            {
                if (snapshot.instances.size() >= Protocol::MaxInstances) return;
                auto& instance = snapshot.instances.emplace_back();
                ++stats.attachmentCount;
                instance.owner = ped.entity;
                instance.modelIndex = ped.model;
                instance.flags = ped.flags;
                instance.contact = contact;
                instance.waterZ = waterZ;
                instance.mesh = std::move(mesh);
                instance.overrideTexture = diffuse;
                instance.detailedTexture = true;
                instance.closeTexture = ped.distanceSquared <= CloseTextureRadiusSquared;
                std::memcpy(instance.objectToWorld, transform.rows, sizeof(instance.objectToWorld));
                stats.triangles += instance.mesh->indices.size() / 3;
            }
        }
    }

    // Row-vector 4x3 affine skinning matrix (rows 0..2 = linear 3x3, row 3 = translation).
    // Read live world-space skinning matrices (relative to the entity for FP32 precision).
    // CPed +0x7B4 or CVehicle +0xDC4 -> fragInst, +0x64 -> fragCacheEntry, +0x160 -> crSkeleton (fallback CPed +0x100).
    // crSkeleton +0x04 -> crSkeletonData (+0x00 = crBoneData stride 0xE0, +0x60 = defaultPos; +0x0C = invBindRot stride 0x40),
    // crSkeleton +0x14 -> m_pWorldMatrices (stride 0x40, world-space bone matrices), +0x10 -> boneCount.
    // p_world = ((p_bind - defaultPos[b]) * invBindRot[b]) * worldMat[b]
    bool ReadSkinMatrices(uintptr_t entity, const float position[3], std::vector<SkinMatrix>& out, BoneMask* movingParts = nullptr, PedPose* pedPose = nullptr,
        uintptr_t vehicleModel = 0)
    {
        const bool vehicle = movingParts != nullptr;
        out.clear();
        const auto fragInst = Read<uintptr_t>(entity + (vehicle ? 0xDC4 : 0x7B4));
        const auto cacheEntry = fragInst > 0x10000 ? Read<uintptr_t>(fragInst + 0x64) : 0;
        auto skeleton = cacheEntry > 0x10000 ? Read<uintptr_t>(cacheEntry + 0x160) : 0;
        if (!vehicle && skeleton <= 0x10000)
            skeleton = Read<uintptr_t>(entity + 0x100);
        if (skeleton <= 0x10000)
            return false;
        const auto skelData = Read<uintptr_t>(skeleton + 0x04);
        const auto worldMats = Read<uintptr_t>(skeleton + 0x14);
        const auto boneCount = Read<uint32_t>(skeleton + 0x10);
        if (skelData <= 0x10000 || worldMats <= 0x10000 || !boneCount || boneCount > 192)
            return false;
        const auto boneData = Read<uintptr_t>(skelData + 0x00);
        // Vehicles with identity bind rotations omit this table (e.g. Habanero).
        // A failed pointer read must not be interpreted as that representation.
        uintptr_t invRot{};
        if (boneData <= 0x10000 || !Copy(&invRot, skelData + 0x0C, sizeof(invRot)) ||
            (invRot <= 0x10000 && !(vehicle && invRot == 0)))
            return false;

        float root[3];
        if (!Copy(root, worldMats + 0x30, sizeof(root)))
            return false;
        const Vector rootOffset{ root[0] - position[0], root[1] - position[1], root[2] - position[2] };
        const float rootDistanceSquared = Dot(rootOffset, rootOffset);
        if (!std::isfinite(rootDistanceSquared))
            return false;
        // The game can keep old world matrices for culled peds. Keep the last shape attached to
        // the current entity if its skeleton root is still anchored to an older world position.
        constexpr float maxRootOffsetSquared = 4.0f * 4.0f;
        const auto* poseOrigin = vehicle || rootDistanceSquared > maxRootOffsetSquared ? root : position;

        if (pedPose)
        {
            pedPose->worldMatrices = worldMats;
            pedPose->count = boneCount;
            std::memcpy(pedPose->origin, poseOrigin, sizeof(pedPose->origin));
        }
        // CE 0xA49B40 checks the translation of the live component matrix
        // (0x4D0353). The script native exposes only slots 30..33. The
        // model table also has the front and rear screens at 28 and 29.
        BoneMask windows, collapsed;
        if (vehicle && vehicleModel && SceneCEBase())
        {
            const auto components = Read<uintptr_t>(vehicleModel + 0xCC);
            int32_t indices[6]{};
            if (components > 0x10000 && Copy(indices,components+28*sizeof(int32_t),sizeof(indices)))
                for (auto index : indices)
                    if (index > 0 && uint32_t(index) < boneCount) windows[index] = true;
        }
        out.resize(boneCount);
        for (uint32_t b = 0; b < boneCount; ++b)
        {
            float bt[3]{}, ir[4][4]{}, wm[4][4]{};
            if (!Copy(bt, boneData + size_t(b) * 0xE0 + 0x60, sizeof(bt)) ||
                (invRot && !Copy(ir, invRot + size_t(b) * 0x40, sizeof(ir))) ||
                !Copy(wm, worldMats + size_t(b) * 0x40, sizeof(wm)))
            {
                out.clear();
                return false;
            }
            // Test before removing the chassis origin. Zero in local space
            // also describes intact rigid parts. Never collapse the root.
            if (vehicle && b && wm[3][0] == 0.f && wm[3][1] == 0.f && wm[3][2] == 0.f)
            {
                if (windows[b]) collapsed[b] = true;
                else
                {
                    const auto name = Read<uintptr_t>(boneData + size_t(b)*0xE0);
                    char bone[24]{};
                    if (name && Copy(bone,name,sizeof(bone)-1))
                        for (const char* pane : {"windscreen","windscreen_r","window_lf","window_rf","window_lr","window_rr"})
                            if (std::strcmp(bone,pane)==0) collapsed[b] = true;
                }
            }
            // Preserve a hidden extra before applying the ordinary fallback
            // for uninitialised slots. Multiple parts can share this mesh.
            if (!SceneSkin::UsableBone(wm, root, vehicle))
            {
                if (!b) return false;
                if (vehicle && !collapsed[b])
                {
                    const auto name = Read<uintptr_t>(boneData + size_t(b)*0xE0);
                    char bone[24]{};
                    if (name && Copy(bone,name,sizeof(bone)-1) && SceneSkin::HiddenVehicleExtra(bone,wm,root))
                        collapsed[b] = true;
                }
                out[b] = out.front();
                continue;
            }
            auto& dst = out[b].m;
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 3; ++c)
                    dst[r][c] = !invRot ? wm[r][c] : ir[r][0] * wm[0][c] + ir[r][1] * wm[1][c] + ir[r][2] * wm[2][c];
            }
            for (int c = 0; c < 3; ++c)
                dst[3][c] = -(bt[0] * dst[0][c] + bt[1] * dst[1][c] + bt[2] * dst[2][c]) + (wm[3][c] - poseOrigin[c]);
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 3; ++c)
                    if (!std::isfinite(dst[r][c]))
                    {
                        out.clear();
                        return false;
                    }
        }
        if (movingParts)
        {
            // Make the entire pose relative to the chassis. The game can
            // update skeleton and entity placement on different frames. Both
            // static panels and articulated lenses must use the same TLAS basis.
            const auto chassis = out.front();
            const auto& basis = chassis.m;
            for (int i = 0; i < 3; ++i)
                for (int j = i; j < 3; ++j)
                {
                    float dot = 0.f;
                    for (int k = 0; k < 3; ++k) dot += basis[i][k] * basis[j][k];
                    if (std::abs(dot - (i == j ? 1.f : 0.f)) > 0.001f) return false;
                }
            movingParts->reset();
            for (uint32_t b = 0; b < boneCount; ++b)
            {
                const auto skin = out[b];
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 3; ++c)
                    {
                        float value = 0.f;
                        for (int k = 0; k < 3; ++k)
                            value += (skin.m[r][k] - (r == 3 ? basis[3][k] : 0.f)) * basis[c][k];
                        if (!std::isfinite(value)) return false;
                        out[b].m[r][c] = value;
                        // Ignore quantization of world coordinates on rigid parts.
                        if (std::abs(value - (r == c ? 1.f : 0.f)) > (r == 3 ? 0.002f : 0.0005f))
                            (*movingParts)[b] = true;
                    }
            }
            // Send a pose even if the remaining bones are rigid. A zero
            // matrix leaves these triangles with no area for any ray.
            for (uint32_t b = 1; b < boneCount; ++b)
                if (collapsed[b]) out[b] = {};
            *movingParts |= collapsed;
        }
        return true;
    }

    // Game thread only. Pool references include the slot generation. Cache the
    // expensive deformation queries independently of animation and lamp updates.
    struct VehicleState
    {
        uint64_t sampled = 0;
        uint32_t dirt = 0, flats = 0;
        bool boat = false, heli = false;
        std::shared_ptr<const std::vector<SkinMatrix>> damage;
    };
    std::unordered_map<int32_t, VehicleState> vehicleStates;

    VehicleState ReadVehicleState(const Candidate& c, const Model& model, uint64_t now, unsigned& budget)
    {
        const auto pool = CVehicle::GetCheckedVehiclePool();
        if (!pool) return {};
        const auto car = pool->GetIndex(reinterpret_cast<void*>(c.entity));
        auto& current = vehicleStates[car];
        if (now - current.sampled < 250 || !budget || !Natives::DoesVehicleExist(car)) return current;
        --budget;
        current = {};
        current.sampled = now;
        const auto hash = Read<uint32_t>(model.info + 0x3c);
        current.boat = Natives::IsThisModelABoat(hash);
        current.heli = Natives::IsThisModelAHeli(hash);
        if (c.distanceSquared > 45.f*45.f || Natives::IsCarDead(car)) return current;
        float dirt = 0;
        Natives::GetVehicleDirtLevel(car, &dirt);
        if (std::isfinite(dirt)) current.dirt = uint32_t(std::clamp(dirt / 15.f, 0.f, 1.f)*255.f + 0.5f);
        if (current.boat || current.heli) return current;
        for (uint32_t t : {0u,1u,4u,5u})
            if (Natives::IsCarTyreBurst(car,t)) current.flats |= 1u << t;
        if (c.distanceSquared > 26.f*26.f) return current;
        // A 3x3x3 grid of displacement samples in model coordinates. Preserve the bind
        // geometry and interpolate the field on the GPU only for dented panels.
        auto field = std::make_shared<std::vector<SkinMatrix>>(8);
        for (int k = 0; k < 3; ++k)
        {
            const float size = model.box[1][k] - model.box[0][k];
            if (size < 0.1f || size > 20.f) return current;
            (*field)[0].m[0][k] = model.box[0][k];
            (*field)[0].m[1][k] = 1.f/size;
        }
        bool bent = false;
        const auto coordinate = [&](int axis, int index)
        {
            return model.box[0][axis] + (model.box[1][axis] - model.box[0][axis]) * (0.5f * index);
        };
        for (int corner = 0; corner < 27; ++corner)
        {
            Vector3 delta{};
            Natives::GetCarDeformationAtPos(car, coordinate(0,corner%3), coordinate(1,(corner/3)%3),
                coordinate(2,corner/9), &delta);
            const float d2 = delta.fX*delta.fX + delta.fY*delta.fY + delta.fZ*delta.fZ;
            if (!(d2 <= 2.25f)) continue;
            bent |= d2 > 0.0004f;
            auto& offset = (*field)[1 + corner/4].m[corner%4];
            offset[0] = delta.fX;
            offset[1] = delta.fY;
            offset[2] = delta.fZ;
        }
        if (bent) current.damage = field;
        return current;
    }

    bool ConvertLight(const rage::CLightSource* light, Protocol::Light& entry)
    {
        if (light->mType != rage::LT_POINT && light->mType != rage::LT_SPOT)
            return false;
        if (!std::isfinite(light->mRadius) || light->mRadius <= 0.25f ||
            !std::isfinite(light->mIntensity) || light->mIntensity <= 0.001f ||
            !std::isfinite(light->mPosition.x) || !std::isfinite(light->mPosition.y) || !std::isfinite(light->mPosition.z) ||
            !std::isfinite(light->mColor.x) || !std::isfinite(light->mColor.y) || !std::isfinite(light->mColor.z))
            return false;
        entry = {};
        entry.Position[0] = light->mPosition.x;
        entry.Position[1] = light->mPosition.y;
        entry.Position[2] = light->mPosition.z;
        entry.InverseRadius = 1.0f / light->mRadius;
        const float intensity = (std::min)(light->mIntensity, 32.0f);
        entry.Color[0] = (std::max)(0.0f, light->mColor.x) * intensity;
        entry.Color[1] = (std::max)(0.0f, light->mColor.y) * intensity;
        entry.Color[2] = (std::max)(0.0f, light->mColor.z) * intensity;
        if (entry.Color[0] + entry.Color[1] + entry.Color[2] <= 0.001f)
            return false;
        if (light->mType == rage::LT_SPOT)
        {
            entry.Flags |= Protocol::LightFlags::Spot;
            const float dx = light->mDirection.x, dy = light->mDirection.y, dz = light->mDirection.z;
            if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz) ||
                !std::isfinite(light->mOuterConeAngle) || !std::isfinite(light->mInnerConeAngle))
                return false;
            const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (len > 1e-4f)
            {
                entry.Direction[0] = dx / len;
                entry.Direction[1] = dy / len;
                entry.Direction[2] = dz / len;
            }
            // CLightSource stores cosines already (a typical street lamp has 0.64 / 0.26).
            entry.OuterCos = std::clamp(light->mOuterConeAngle, -1.0f, 1.0f);
            entry.InnerCos = std::clamp(light->mInnerConeAngle, entry.OuterCos, 1.0f);
        }
        if (light->mFlags & rage::LF_FILLER)
        {
            entry.Flags |= Protocol::LightFlags::Fill;
            // Room fixtures often supply all the direct light on nearby walls.
            // Keep their diffuse lobe while allowing geometry to cast shadows.
            constexpr auto roomMask = rage::LF_INTERIOR | rage::LF_EXTERIOR | rage::LF_VEHICLE | rage::LF_TRAFFIC;
            if ((light->mFlags & roomMask) == rage::LF_INTERIOR)
                entry.Flags |= Protocol::LightFlags::OccludeFill;
        }
        else if ((light->mFlags & rage::LF_SHAFT) && std::isfinite(light->mVolumeScale) &&
            std::isfinite(light->mVolumeIntensity))
            entry.Flags |= Protocol::LightFlags::Volume(light->mVolumeScale,light->mVolumeIntensity);
        // Fire and explosion lights also carry LF_TRAFFIC, together with LF_MAP.
        if ((light->mFlags & (rage::LF_TRAFFIC | rage::LF_MAP | rage::LF_VEHICLE)) == rage::LF_TRAFFIC)
            entry.Flags |= Protocol::LightFlags::FixedSource;
        if (light->mFlags & rage::LF_VEHICLE)
        {
            entry.Flags |= Protocol::LightFlags::Vehicle;
            if (light->mType == rage::LT_SPOT && !(light->mFlags & rage::LF_FILLER))
            {
                if (SceneCEBase())
                    entry.Pad[0] = float(VehicleBeamHistoryKey(uint32_t(light->mCastShadows)));
                const float gain = Protocol::VehicleSpotGain(entry,light->mProjTexHash != 0);
                for (auto& channel : entry.Color) channel *= gain;
            }
        }
        // Provisional until matched against the static glass in this snapshot.
        constexpr auto required = rage::LF_MAP | rage::LF_EXTERIOR | rage::LF_FILLER;
        constexpr auto exclude = rage::LF_VEHICLE | rage::LF_TRAFFIC | rage::LF_STATIC_SHADOW | rage::LF_DYNAMIC_SHADOW;
        if (light->mType == rage::LT_POINT && (light->mFlags & (required | exclude)) == required)
            entry.Flags |= Protocol::LightFlags::Window;
        // A vehicle beam lights the scene. Its visible aperture comes from
        // the lens mesh, as do the phased lenses on traffic signals.
        if (!(light->mFlags & (rage::LF_FILLER | rage::LF_TRAFFIC | rage::LF_VEHICLE)) &&
            (light->mFlags & rage::LF_MAP) && (light->mType == rage::LT_SPOT || light->mCoronaTexHash))
            entry.Flags |= Protocol::LightFlags::Lamp;
        return true;
    }

    uintptr_t SceneCEBase()
    {
        namespace ce = fusionfix::shadows::ce;
        static const uintptr_t base = []() -> uintptr_t
        {
            const auto image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            IMAGE_DOS_HEADER dos{};
            IMAGE_NT_HEADERS32 nt{};
            if (!Copy(&dos, image, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
                dos.e_lfanew > 0x1000 || !Copy(&nt, image + dos.e_lfanew, sizeof(nt)) ||
                nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.TimeDateStamp != ce::Timestamp ||
                nt.OptionalHeader.SizeOfImage != ce::ImageSize)
                return 0;
            return image;
        }();
        return base;
    }

    // A UV controller belongs to a placement. Several signs sharing the same
    // shader can have different clip clocks. Resolve the matching 64-byte
    // channel while collecting static geometry, before the render thread
    // overwrites the shared shader parameters with another placement.
    uint16_t BindSignTrack(uintptr_t entity, uint16_t model, uintptr_t shader)
    {
        auto& tracks = staticCache.signTracks;
        const auto base = SceneCEBase();
        if (!base || tracks.size() >= Protocol::MaxEmissiveDraws) return 0;
        const auto handler = Read<uintptr_t>(entity + 0x34);
        const auto controller = handler ? Read<uintptr_t>(handler + 4) : 0;
        if (!controller || Read<uintptr_t>(controller) != base + 0xaf9b54) return 0;
        const auto count = Read<uint16_t>(controller + 8);
        if (!count || count > 256 || Read<uint16_t>(controller + 4) < 16 + 64 * count) return 0;
        for (uint16_t i = 0; i < count; ++i)
        {
            const auto channel = controller + 16 + 64 * i;
            if (Read<uintptr_t>(channel + 48) != shader || !Read<uintptr_t>(channel + 4)) continue;
            const auto existing = std::ranges::find_if(tracks, [&](const SignTrack& t) {
                return t.entity == entity && t.shader == shader;
            });
            if (existing != tracks.end()) return uint16_t(1 + (existing - tracks.begin()));
            tracks.push_back({entity, controller, shader, model, i});
            return uint16_t(tracks.size());
        }
        return 0;
    }

    // CE's UV evaluator only writes the controller's clock and two rows.
    // Evaluate a one-channel copy on the game thread. No draw or mutation
    // of the native material is needed for an offscreen reflection.
    bool SampleSignTrack(const SignTrack& track, SignUV& uv)
    {
        const auto base = SceneCEBase();
        const auto handler = Read<uintptr_t>(track.entity + 0x34);
        const auto controller = track.controller;
        if (!base || !handler || Read<uint16_t>(track.entity + 0x2e) != track.model ||
            Read<uintptr_t>(handler + 4) != controller || Read<uintptr_t>(controller) != base + 0xaf9b54 ||
            Read<uint16_t>(controller + 8) <= track.slot ||
            Read<uintptr_t>(base + 0xaf9b54 + 12) != base + 0x9cedb0) return false;
        struct alignas(16) Channel
        {
            uint32_t vtable, size, count, dictionary;
            uint32_t start, clip, uTrack, vTrack;
            float u[4], v[4];
            uint32_t shader, uSlot, vSlot, pad;
        } item{};
        static_assert(sizeof(Channel) == 80);
        if (!Copy(&item, controller, 16) ||
            !Copy(&item.start, controller + 16 + 64 * track.slot, 64) || item.shader != track.shader ||
            !item.clip || (!item.uTrack && !item.vTrack)) return false;
        const float duration = Read<float>(item.clip + 12);
        if (!(duration > 0.f && duration <= 3600.f)) return false;
        item.count = 1;
        item.size = sizeof(item);
        // CE resets after the last key. A culled controller can be many
        // cycles behind. Advance only the copy, using the same game clock.
        const auto now = Read<uint32_t>(base + 0xd735b4);
        const float keys = duration * 30.f + 1.f;
        const auto period = uint32_t(std::ceil(duration * 1000.f * (std::floor(keys) + 1.f) / keys));
        if (period && now > item.start) item.start += ((now - item.start) / period) * period;
        __try
        {
            using Evaluate = void (__thiscall*)(void*, uintptr_t);
            reinterpret_cast<Evaluate>(base + 0x9cedb0)(&item, track.entity);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        for (int i = 0; i < 3; ++i)
        {
            if (!(std::abs(item.u[i]) <= 65536.f && std::abs(item.v[i]) <= 65536.f)) return false;
            uv[i] = item.u[i];
            uv[3+i] = item.v[i];
        }
        return true;
    }

    // CE 0xAF9050 selects the longer cycle by the pole position. 0xD21040 classifies
    // the head's world X axis by heading (60..150 or 240..330 degrees).
    uint32_t SignalGroup(const Instance& instance)
    {
        const auto& axis = instance.mesh->signalAxis;
        const auto& m = instance.objectToWorld;
        const float x = m[0][0] * axis[0] + m[0][1] * axis[1] + m[0][2] * axis[2];
        const float y = m[1][0] * axis[0] + m[1][1] * axis[1] + m[1][2] * axis[2];
        const float heading = std::atan2(-x, y) * 57.295776f;
        uint32_t group = (heading > 60 && heading < 150) || (heading > -120 && heading < -30) ? 1u : 2u;
        if (const auto base = SceneCEBase())
        {
            const auto count = Read<uint32_t>(base + 0x11FFBCC);
            for (unsigned i = 0; i < count && i < 64; ++i)
            {
                float bounds[6];
                if (Copy(bounds, base + 0x11FFEC0 + i * 32, sizeof(bounds)) &&
                    m[0][3] >= bounds[0] && m[0][3] <= bounds[4] && m[1][3] >= bounds[1] && m[1][3] <= bounds[5])
                    return group + 2;
            }
        }
        return group;
    }

    // CE 0xD210E0 and 0xD21140. BM_traff_colors runs top to bottom red, amber, green.
    uint32_t SignalRows()
    {
        const auto base = SceneCEBase();
        const uint32_t ms = base ? Read<uint32_t>(base + 0xD73608) :
            (CTimer::m_snTimeInMilliseconds ? uint32_t(*CTimer::m_snTimeInMilliseconds) : 0u);
        auto cycle = [](uint32_t t, uint32_t green)
        {
            const uint32_t first = t < green ? 2u : t < green + 2500 ? 1u : 0u;
            const uint32_t second = t < green + 2500 ? 0u : t < green + 12500 ? 2u : 1u;
            return first | (second << 2);
        };
        return cycle(ms % 25000, 10000) | (cycle(ms % 40000, 25000) << 4);
    }

    void CaptureSubmittedLights()
    {
        namespace allocation = fusionfix::shadows::ce::allocation;
        const auto base = SceneCEBase();
        if (!base || !reflectionsEnabled.load(std::memory_order_relaxed))
            return;
        const auto address = Read<uintptr_t>(base + allocation::LightArrayPointerRva);
        const auto count = Read<uint32_t>(base + allocation::LightCountRva);
        static uint64_t nextSerial = 0;
        const auto serial = ++nextSerial;
        auto* command = new BindSceneDC(serial);
        if (!command) return;
        {
            std::lock_guard lock(lightMutex);
            auto& slot = pendingScenes[serial % pendingScenes.size()];
            slot.serial = serial;
            slot.snapshot = published.load();
            slot.hidePlayerHead = FirstPersonHidesHead();
            slot.signals = SignalRows();
            slot.flashes.count = CopyEmergencyLightPositions(slot.flashes.positions, std::size(slot.flashes.positions));
            slot.emitters.clear();
            if (slot.flashes.count && CTimer::m_frameCount)
            {
                const auto stamp = *CTimer::m_frameCount;
                std::lock_guard guard(sirenLock);
                for (const auto& emitter : sirenPositions)
                    if (emitter.frame && emitter.frame == stamp) slot.emitters.push_back(emitter);
            }
            slot.lights.resize(address > 0x10000 && count <= 4096 ? count : 0);
            if (!slot.lights.empty() && !Copy(slot.lights.data(), address, count * sizeof(rage::CLightSource)))
                slot.lights.clear();
            constexpr auto fire = rage::LF_TRAFFIC | rage::LF_MAP;
            fireCount=0;
            for (const auto& source:slot.lights)
                if ((source.mFlags & fire)==fire && !(source.mFlags & rage::LF_VEHICLE) && fireCount<fireSamples.size())
                    fireSamples[fireCount++]={source.mPosition.x,source.mPosition.y,source.mPosition.z};
        }
        command->Append();
    }

    // A single material can span a row of unrelated shops. Recover each upright
    // rectangle from a triangle with a vertical edge instead of using mesh bounds.
    void CollectWindows(const Instance& inst, WindowList& panels)
    {
        const auto& mesh = *inst.mesh;
        if ((!mesh.window && !mesh.facade) || mesh.emissiveMultiplier <= 0.0f) return;
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
        {
            const Vector v[] = { inst.WorldVertex(mesh.indices[i]), inst.WorldVertex(mesh.indices[i+1]),
                inst.WorldVertex(mesh.indices[i+2]) };
            for (int j = 0; j < 3; ++j)
            {
                const auto& a = v[j];
                const auto& b = v[(j+1)%3];
                const auto& c = v[(j+2)%3];
                const auto edge = b - a;
                if (edge.x*edge.x + edge.y*edge.y > 0.01f) continue;
                const float h = std::abs(edge.z);
                const Vector across{ c.x-a.x, c.y-a.y, 0.0f };
                const float w = std::sqrt(Dot(across, across));
                if (!(h >= 0.6f && h <= 6.f && w >= 0.5f && w <= 16.f) ||
                    (std::min)(std::abs(c.z-a.z), std::abs(c.z-b.z)) > 0.15f) continue;
                // Only large upright panels can anchor a fill. Keep letters
                // and thin neon strips in the existing sign sampler.
                if (mesh.facade && (h < 1.3f || w < 0.9f || w*h < 2.4f || w > 4.f*h)) continue;
                const auto center = (a + b + across) * 0.5f;
                if (!panels.empty())
                {
                    const auto d = panels.back().center - center;
                    if (Dot(d,d) < 0.0001f && panels.back().night == mesh.emissiveNight && panels.back().shadowOnly == mesh.facade) break;
                }
                // Base UV at the right-angle corner, then two adjacent corners.
                const bool baseA = std::abs(c.z-a.z) < std::abs(c.z-b.z);
                const auto uv = [&](int k) { return mesh.uvs.empty() ? 0u : mesh.uvs[mesh.indices[i + k%3]]; };
                panels.push_back({center, across * (1.f/w), w*0.5f, h*0.5f, mesh.emissiveNight,
                    mesh.id, mesh.emissiveMultiplier, (baseA ? edge.z : -edge.z) > 0.f ? 1.f : -1.f,
                    uv(baseA ? j : j+1), uv(j+2), uv(baseA ? j+1 : j), mesh.facade});
                break;
            }
        }
    }

    using PublishedPanes = std::array<const WindowPanel*, Protocol::MaxWindows>;

    void BindWindowLights(Protocol::FrameData& frame, const WindowList* panels, const PublishedPanes& publishedPanes)
    {
        unsigned matched = 0;
        const Vector eye{frame.EyePosition[0], frame.EyePosition[1], frame.EyePosition[2]};
        for (uint32_t i = 0; i < frame.LightCount; ++i)
        {
            auto& light = frame.Lights[i];
            if (!(light.Flags & Protocol::LightFlags::Window)) continue;
            light.Flags &= ~Protocol::LightFlags::Window;
            // Only a fill seen in the deferred light loop can already be in HDR.
            const bool drawn = light.Pad[1] < 0.f;
            light.Pad[1] = 0.f;
            const WindowPanel* selected = nullptr;
            const Vector pos{light.Position[0], light.Position[1], light.Position[2]};
            if (Dot(pos-eye,pos-eye) > 45.f*45.f) continue;
            if (drawn) light.Flags |= Protocol::LightFlags::OutdoorFill;
            if (!panels) continue;
            float best = 1e9f;
            for (const auto& pane : *panels)
            {
                if (pane.shadowOnly && !drawn) continue;
                if (pane.night && frame.NightEmission < 0.05f) continue;
                const auto d = pos - pane.center;
                const auto& t = pane.tangent;
                const float u = Dot(d,t), depth = d.x*t.y - d.y*t.x;
                if (std::abs(depth) > 2.75f) continue;
                // Fascia lights can sit above the transom and beyond the last
                // pane. Measure to the nearest point of glass, not its centre.
                const float over = (std::max)(0.f, std::abs(u) - pane.halfWidth);
                const float above = d.z - pane.halfHeight;
                const float vertical = (std::max)(0.f, std::abs(d.z) - pane.halfHeight);
                const float edge2 = over*over + vertical*vertical;
                const float distance2 = depth*depth + edge2;
                if (distance2 * light.InverseRadius * light.InverseRadius >= 1.f) continue;
                // Extend the old half-metre bounds only above the opening,
                // within 15% of the light radius and close to this facade.
                if (over > 0.5f || vertical > 0.5f)
                {
                    if (above <= 0.f || distance2 > 2.75f*2.75f || edge2 > 1.5f*1.5f ||
                        edge2 * light.InverseRadius * light.InverseRadius > 0.15f*0.15f) continue;
                }
                const float score = distance2 + 0.01f*(u*u + d.z*d.z) + (pane.shadowOnly ? 1.f : 0.f);
                if (score >= best) continue;
                best = score;
                selected = &pane;
                const float width = (std::min)(pane.halfWidth, 2.5f);
                const float height = (std::min)(pane.halfHeight, 1.6f);
                const auto center = pane.center + t * std::clamp(u, width-pane.halfWidth, pane.halfWidth-width);
                light.Direction[0] = center.x;
                light.Direction[1] = center.y;
                light.Direction[2] = center.z + std::clamp(d.z, height-pane.halfHeight, pane.halfHeight-height);
                light.OuterCos = t.x * width;
                light.InnerCos = t.y * width;
                light.Pad[0] = height;
                light.Flags |= Protocol::LightFlags::Window;
            }
            if (!selected) continue;
            light.Flags &= ~Protocol::LightFlags::OutdoorFill;
            ++matched;
            if (drawn)
            {
                const auto it = std::find(publishedPanes.begin(), publishedPanes.end(), selected);
                if (it != publishedPanes.end()) light.Pad[1] = float(1 + (it - publishedPanes.begin()));
            }
        }
        static uint64_t nextLog = 0;
        if (debugSceneLog && GetTickCount64() >= nextLog)
        {
            FusionLog::Write("RayTracing", "Windows", "%zu panes, %u matched fills\n", panels ? panels->size() : 0, matched);
            nextLog = GetTickCount64() + 3000;
        }
    }

    std::atomic<uint32_t> cinematicKey{0};
    std::atomic<float> screenFadeAlpha{0.0f};
    std::atomic<float> damageVignette{0.0f};
    std::mutex coronaLock;
    Protocol::Sprite coronas[96]{};
    uint32_t coronaCount = 0;
    uint64_t coronaTime = 0;

    // A single vehicle fill can represent many independent rotating lenses.
    // Identify them at the six native corona calls, then take the actual size,
    // intensity and colour from the game's double-buffered render list.
    struct SirenQuad { Protocol::Sprite sprite; float toward; };
    std::vector<SirenQuad> sirenQuads;
    uint32_t sirenFrame = 0;

    void RecordSiren(SafetyHookContext& regs) noexcept
    {
        if (!CTimer::m_frameCount) return;
        // Before CALL, argument six is the position pointer.
        SirenPosition p{};
        if (!Copy(p.xyz, Read<uintptr_t>(regs.esp + 5 * sizeof(uint32_t)), sizeof(p.xyz))) return;
        p.frame = *CTimer::m_frameCount;
        std::lock_guard lock(sirenLock);
        sirenPositions[sirenCursor++ % sirenPositions.size()] = p;
    }

    void SelectSirens(const uint8_t* list, int32_t count, std::vector<uint32_t>& replay)
    {
        const auto* target = RenderSkip::CurrentTarget();
        if (!CTimer::m_frameCount) return;
        const bool main = target && !std::strcmp(target,"FullScreenCopy");
        const bool ssr = main && RenderSkip::pReflectionHistory && RenderSkip::pReflectionHistory(true);
        if (!ssr && !reflectionsEnabled.load(std::memory_order_relaxed)) return;
        const auto serial = FrameHistory::Frame();
        if (serial != sirenFrame) sirenQuads.clear();
        sirenFrame = serial;
        const uint32_t frame = *CTimer::m_frameCount;
        std::array<SirenPosition, 256> recent;
        size_t used = 0;
        {
            std::lock_guard lock(sirenLock);
            for (const auto& p : sirenPositions)
                if (p.frame && frame - p.frame <= 2u) recent[used++] = p;
        }
        if (!used) return;
        for (int32_t i = 0; i < count; ++i)
        {
            const auto* item = list + size_t(i) * 0x20;
            float values[6];
            std::memcpy(values, item, sizeof(values));
            // The six calls use a 10 or 20 cm pull towards the viewer.
            if (values[5] != 0.1f && values[5] != 0.2f) continue;
            if (!(values[3] > 0 && values[3] < 100 && values[4] > 0 && std::isfinite(values[4]))) continue;
            for (size_t j = 0; j < used; ++j)
            {
                const auto* at = recent[j].xyz;
                const float dx = at[0]-values[0], dy = at[1]-values[1], dz = at[2]-values[2];
                if (!(dx*dx+dy*dy+dz*dz < 0.005f*0.005f)) continue;
                if (ssr) replay.push_back(uint32_t(i));
                if (std::ranges::any_of(sirenQuads,[&](const auto& q) {
                    return q.toward == values[5] && q.sprite.Radius == values[3] &&
                        !std::memcmp(q.sprite.Position,values,3*sizeof(float));
                })) break;
                SirenQuad quad{};
                std::copy_n(values, 3, quad.sprite.Position);
                quad.sprite.Radius = values[3];
                quad.sprite.Opacity = 1.f;
                for (int k = 0; k < 3; ++k)
                    quad.sprite.Color[k] = values[4] * (item[0x18 + k] / 255.f);
                quad.toward = values[5];
                sirenQuads.push_back(quad);
                break;
            }
        }
    }

    struct CapturedSprite
    {
        uint32_t frame;
        Protocol::Billboard effect{};
        uintptr_t d3dTex;
        uint32_t texW, texH;
        std::shared_ptr<IDirect3DBaseTexture9> textureRef;
    };
    struct PendingBillboardTex
    {
        uintptr_t d3d = 0;
        uint32_t width = 0, height = 0;
    };
    std::array<PendingBillboardTex, Protocol::MaxBillboards> pendingBillboardTex{};
    std::vector<CapturedSprite> spriteDraws;
    uint32_t capturedSpriteCount = 0;

    bool IsSpriteShader(uint32_t id)
    {
        return id==2536 || id==2537 || id==2538 || id==2540 || id==2541;
    }

    struct EffectBinding : PendingBillboardTex
    {
        std::shared_ptr<IDirect3DBaseTexture9> owner;
    };

    EffectBinding EffectTexture(IDirect3DDevice9* real)
    {
        if (!real) return {};
        uintptr_t boundD3D = 0;
        uint32_t boundW = 0, boundH = 0;
        std::shared_ptr<IDirect3DBaseTexture9> textureRef;
        IDirect3DBaseTexture9* baseTex = nullptr;
        if (SUCCEEDED(real->GetTexture(0, &baseTex)) && baseTex)
        {
            if (baseTex->GetType() == D3DRTYPE_TEXTURE)
            {
                auto* tex2d = static_cast<IDirect3DTexture9*>(baseTex);
                D3DSURFACE_DESC td{};
                if (SUCCEEDED(tex2d->GetLevelDesc(0, &td)) &&
                    (td.Pool == D3DPOOL_MANAGED || td.Pool == D3DPOOL_SYSTEMMEM) &&
                    td.Width >= 8 && td.Height >= 8 && td.Width <= 4096 && td.Height <= 4096)
                {
                    TextureWrites::Identify(tex2d);
                    boundD3D = reinterpret_cast<uintptr_t>(tex2d);
                    boundW = td.Width;
                    boundH = td.Height;
                }
            }
            if (boundD3D) textureRef.reset(baseTex,[](auto* tex){ tex->Release(); });
            else baseTex->Release();
        }
        return {{boundD3D,boundW,boundH},std::move(textureRef)};
    }

    void BindEffectTexture(uint32_t idx, const PendingBillboardTex& binding, bool streaming)
    {
        pendingBillboardTex[idx] = binding;
        if (!binding.d3d) return;
        const auto& slots = link.textures[uint32_t(Protocol::TextureTier::Standard)].slots;
        const TextureKey key{0,binding.d3d,0,false};
        const auto found = slots.find(key);
        if (found != slots.end()) link.shared->Billboards[idx].TextureSlot = found->second.index;
        if (streaming && !link.failedTextures.contains(key))
        {
            if (found == slots.end()) link.moreToSend = true;
            else if (found->second.dirty) link.refreshEffects = true;
        }
    }

    // Texture-only packets share the stable-membership path with pose refits.
    // Revalidate world bindings before reading them. Effect pointers are usable
    // only while this frame holds the corresponding COM references.
    uint32_t RefreshTextures(Protocol::Shared& shared, uint64_t now)
    {
        if (link.refresh.empty() && !link.refreshEffects) return 0;
        TextureDecodeBudget budget;
        size_t bytes = 0;
        std::erase_if(link.refresh,[&](const Connection::Refresh& work) {
            const auto& key = work.key;
            auto& tier = link.textures[uint32_t(work.level)];
            const auto it = tier.slots.find(key);
            if (it == tier.slots.end() || !it->second.dirty || it->second.lastUsedSerial != tier.lastFull) return true;
            const auto& slot = it->second;
            const auto header = key.display ? DisplayHeader(key.texture) : Read<TextureHeader>(key.texture+0x18);
            if (!header.Valid() || header.d3d != key.d3d || (!key.display && Read<uintptr_t>(key.texture+0x48) != key.pixels) ||
                (uint32_t(header.width) | (uint32_t(header.height)<<16)) != slot.dimensions || header.format != slot.format)
            {
                link.moreToSend = true;
                return true;
            }
            PublishTextureTier(key,header.width,header.height,work.level,tier.lastFull,now,budget,bytes,true);
            return !slot.dirty || link.failedTextures.contains(key);
        });
        if (link.refreshEffects)
        {
            link.refreshEffects = false;
            constexpr auto level = Protocol::TextureTier::Standard;
            auto& tier = link.textures[uint32_t(level)];
            std::bitset<Protocol::MaxTextureSlots> visited;
            for (uint32_t i=0; i<shared.BillboardCount; ++i)
            {
                const auto& binding = pendingBillboardTex[i];
                const uint32_t index = shared.Billboards[i].TextureSlot;
                if (!binding.d3d || !index || index > visited.size() || visited[index-1]) continue;
                visited.set(index-1);
                const TextureKey key{0,binding.d3d,0,false};
                const auto it = tier.slots.find(key);
                if (it == tier.slots.end() || it->second.index != index || !it->second.dirty) continue;
                PublishTextureTier(key,binding.width,binding.height,level,tier.lastFull,now,budget,bytes,true);
            }
        }
        if (bytes)
        {
            ++link.textureDeltas;
            link.deltaBytes += bytes;
            reportedTextureBytes.store(link.textureBytes,std::memory_order_relaxed);
        }
        return uint32_t(bytes);
    }

    // Consume a CPU copy only. Never read a mapped device buffer here.
    void ObserveSprites(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT first, UINT vertices, UINT triangles,
        const void* indices, D3DFORMAT format, const void* data, UINT stride)
    {
        if (RenderSkip::decalTarget || !reflectionsEnabled.load(std::memory_order_relaxed) || !data || stride < 28 || stride > 256 ||
            !triangles || triangles > 65536 || spriteDraws.size() >= Protocol::MaxBillboards ||
            (indices && format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32)) return;
        auto* real = RageDirect3DDevice9::RealDevice(device);
        IDirect3DVertexShader9* vs = nullptr;
        if (!real || FAILED(real->GetVertexShader(&vs)) || !vs) return;
        const auto id = DrawCapture::ShaderNumber(vs,false);
        vs->Release();
        const bool isSprite = IsSpriteShader(id);
        if (!isSprite)
        {
            // Exclude HUD, minimap and auxiliary passes with unrelated c0..3.
            const auto* target = RenderSkip::CurrentTarget();
            if (!target || (std::strcmp(target,"FullScreenCopy") && std::strcmp(target,"_DEFERRED_GBUFFER_0_"))) return;
        }
        DWORD dst = 0;
        float world[4][4];
        if (FAILED(real->GetRenderState(D3DRS_DESTBLEND,&dst)) ||
            (dst != D3DBLEND_ONE && dst != D3DBLEND_INVSRCALPHA && dst != D3DBLEND_SRCCOLOR && dst != D3DBLEND_ZERO) ||
            FAILED(real->GetVertexShaderConstantF(0,world[0],4))) return;
        namespace B = Protocol::BillboardFlags;
        DWORD blend = 0, src = 0, op = 0;
        // These mesh particle variants transform POSITION by c0..3. Screen
        // space variants can use unrelated transform registers.
        const bool meshParticle = id == 2543 || id == 2547 || id == 2548 || id == 2552;
        if (isSprite && ((triangles & 1u) || (type != D3DPT_TRIANGLELIST && triangles != 2))) return;
        if (FAILED(real->GetRenderState(D3DRS_ALPHABLENDENABLE,&blend)) || !blend ||
            FAILED(real->GetRenderState(D3DRS_SRCBLEND,&src)) ||
            FAILED(real->GetRenderState(D3DRS_BLENDOP,&op)) || op != D3DBLENDOP_ADD) return;
        uint32_t flags = (RenderSkip::effectTarget ? B::Covered : 0u) |
            (isSprite ? B::SoftDepth | B::Lit : B::Triangle | B::Lit);
        if ((dst == D3DBLEND_SRCCOLOR && src == D3DBLEND_ZERO) || (dst == D3DBLEND_ZERO && src == D3DBLEND_DESTCOLOR))
            flags = (flags & ~B::Lit) | B::Multiply;
        else
        {
            if (dst != D3DBLEND_INVSRCALPHA && !(dst == D3DBLEND_ONE && (isSprite || meshParticle))) return;
            if (src == D3DBLEND_ONE) flags |= B::Premultiplied;
            else if (src != D3DBLEND_SRCALPHA) return;
        }
        DWORD enabled = 0, ref = 0, func = 0;
        if (SUCCEEDED(real->GetRenderState(D3DRS_ALPHATESTENABLE,&enabled)) && enabled &&
            SUCCEEDED(real->GetRenderState(D3DRS_ALPHAREF,&ref)) && SUCCEEDED(real->GetRenderState(D3DRS_ALPHAFUNC,&func)))
        {
            if (func == D3DCMP_NEVER) return;
            if (func >= D3DCMP_LESS && func < D3DCMP_ALWAYS)
                flags |= ((func-1u) << B::TestShift) | ((ref&255u) << B::ReferenceShift);
        }
        IDirect3DVertexDeclaration9* decl = nullptr;
        if (FAILED(real->GetVertexDeclaration(&decl)) || !decl) return;
        D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH+1]{};
        UINT count = MAXD3DDECLLENGTH+1;
        const auto hr = decl->GetDeclaration(elements,&count);
        decl->Release();
        if (FAILED(hr) || count > MAXD3DDECLLENGTH+1) return;
        UINT pos = UINT32_MAX, size = UINT32_MAX, color = UINT32_MAX, texcoord = UINT32_MAX;
        for (UINT i = 0; i < count; ++i)
        {
            const auto& e = elements[i];
            if (e.Stream || e.UsageIndex) continue;
            if (e.Usage == D3DDECLUSAGE_POSITION && (e.Type == D3DDECLTYPE_FLOAT3 || e.Type == D3DDECLTYPE_FLOAT4)) pos = e.Offset;
            if (e.Usage == D3DDECLUSAGE_NORMAL && (e.Type == D3DDECLTYPE_FLOAT3 || e.Type == D3DDECLTYPE_FLOAT4)) size = e.Offset;
            if (e.Usage == D3DDECLUSAGE_COLOR && e.Type == D3DDECLTYPE_D3DCOLOR) color = e.Offset;
            if (e.Usage == D3DDECLUSAGE_TEXCOORD && (e.Type == D3DDECLTYPE_FLOAT2 || e.Type == D3DDECLTYPE_FLOAT4)) texcoord = e.Offset;
        }
        if (pos > stride-12 || color > stride-4 || (isSprite ? size > stride-12 : texcoord > stride-8)) return;
        const auto binding = EffectTexture(real);
        if (!isSprite || (flags & B::Multiply))
        {
            if (!binding.d3d) return;
            flags |= B::RequireTexture;
        }
        const auto frame = FrameHistory::Frame();
        // A strip or fan uses N+2 entries. Only the buffered particle mirror
        // supplies a compact sequence of four vertices per two list triangles.
        const bool compact = type == D3DPT_TRIANGLELIST && !indices && vertices == triangles*2;
        const auto vertex = [&](UINT tri, UINT k, uintptr_t& address) {
            UINT i = tri*3+k;
            if (type == D3DPT_TRIANGLESTRIP) i = tri+k;
            else if (type == D3DPT_TRIANGLEFAN) i = k ? tri+k : 0u;
            else if (compact) i = (tri/2)*4+(tri&1)+k;
            if (indices)
            {
                const UINT bytes = format == D3DFMT_INDEX16 ? 2 : 4;
                const uint64_t ptr = uint64_t(uintptr_t(indices))+i*bytes;
                i = 0;
                if (ptr > UINTPTR_MAX-bytes || !Copy(&i,uintptr_t(ptr),bytes)) return false;
            }
            if (i < first || i-first >= vertices) return false;
            const auto ptr = uint64_t(uintptr_t(data))+uint64_t(i)*stride;
            if (ptr > UINTPTR_MAX-stride) return false;
            address = uintptr_t(ptr);
            return true;
        };
        const auto position = [&](uintptr_t address, float* out) {
            float p[3];
            if (!Copy(p,address+pos,sizeof(p))) return false;
            for (int k = 0; k < 3; ++k)
            {
                out[k] = world[3][k]+p[0]*world[0][k]+p[1]*world[1][k]+p[2]*world[2][k];
                if (!(std::abs(out[k]) < 20000.f)) return false;
            }
            return true;
        };
        const auto readUV = [&](uintptr_t address, float* uv) {
            return texcoord <= stride-8 && Copy(uv,address+texcoord,8) &&
                std::abs(uv[0]) <= 8.f && std::abs(uv[1]) <= 8.f;
        };
        for (UINT tri = 0; tri < triangles && tri < 1024 && spriteDraws.size() < Protocol::MaxBillboards; tri += isSprite ? 2 : 1)
        {
            CapturedSprite draw{};
            auto& b = draw.effect;
            b.Flags = flags;
            if (!isSprite)
            {
                bool valid = true;
                for (UINT j = 0; j < 3; ++j)
                {
                    uintptr_t addr;
                    float uv[2];
                    uint32_t argb;
                    auto& v = b.Corners[j];
                    if (!vertex(tri,j,addr) || !position(addr,v.Offset) || !readUV(addr,uv) || !Copy(&argb,addr+color,4))
                    {
                        valid = false;
                        break;
                    }
                    v.UV = PackHalf2(uv[0],uv[1]);
                    b.Colors[j] = (argb & 0xff00ff00u) | ((argb >> 16) & 255u) | ((argb & 255u) << 16);
                    for (int k = 0; k < 3; ++k) b.Position[k] += v.Offset[k]/3.f;
                }
                if (!valid) continue;
                float r2 = 0.f;
                for (auto& v : b.Corners)
                {
                    float d2 = 0.f;
                    for (int k = 0; k < 3; ++k)
                    {
                        v.Offset[k] -= b.Position[k];
                        d2 += v.Offset[k]*v.Offset[k];
                    }
                    r2 = (std::max)(r2,d2);
                }
                b.Radius = std::sqrt(r2);
                b.Opacity = dst == D3DBLEND_ONE ? 1.f : -1.f;
                std::fill_n(b.Color,3,1.f);
            }
            else
            {
                uintptr_t addr;
                float corner[3];
                uint32_t argb;
                if (!vertex(tri,0,addr) || !position(addr,b.Position) || !Copy(corner,addr+size,sizeof(corner)) ||
                    !std::isfinite(corner[2]) || !Copy(&argb,addr+color,4) || !(argb >> 24)) continue;
                b.Rotation = corner[2];
                b.Radius = std::sqrt(corner[0]*corner[0]+corner[1]*corner[1]);
                for (int k = 0; k < 3; ++k) b.Color[k] = float((argb >> (16-8*k)) & 255u)/255.f;
                b.Opacity = (dst == D3DBLEND_ONE ? 1.f : -1.f)*float(argb >> 24)/255.f;
                for (int k = 0; k < 2; ++k)
                {
                    b.Size[k] = std::abs(corner[k]) > 0.001f ? std::abs(corner[k]) : b.Radius;
                    b.UvMin[k] = 9.f;
                    b.UvMax[k] = -9.f;
                }
                for (UINT v = 0; v < 6; ++v)
                {
                    float uv[2];
                    if (!vertex(tri+v/3,v%3,addr) || !readUV(addr,uv)) continue;
                    for (int k = 0; k < 2; ++k)
                    {
                        b.UvMin[k] = (std::min)(b.UvMin[k],uv[k]);
                        b.UvMax[k] = (std::max)(b.UvMax[k],uv[k]);
                    }
                }
                for (int k = 0; k < 2; ++k)
                    if (b.UvMax[k] <= b.UvMin[k]+1e-4f) { b.UvMin[k] = 0.f; b.UvMax[k] = 1.f; }
            }
            if (!(b.Radius > 0.006f && b.Radius < 5.f)) continue;
            draw.frame = frame;
            draw.d3dTex = binding.d3d;
            draw.texW = binding.width;
            draw.texH = binding.height;
            draw.textureRef = binding.owner;
            spriteDraws.push_back(std::move(draw));
        }
    }

#include "dxrparticles.inl"
#include "dxrdistant.inl"

    void FillSprites(Protocol::FrameData& out, const std::vector<rage::CLightSource>& submitted,
        std::span<const Protocol::Light> apertures, std::span<const Protocol::Light> lights,
        std::span<const SirenPosition> emitters)
    {
        namespace Sprites = RenderScene::ReflectionSprites;
        auto& fx = out.Fx;
        const auto frame = FrameHistory::Frame();
        std::erase_if(spriteDraws,[frame](const auto& d){ return frame-d.frame > 1u; });
        const auto distance2 = [](const float* a, const float* b) {
            float x = a[0]-b[0], y = a[1]-b[1], z = a[2]-b[2];
            return x*x + y*y + z*z;
        };
        // Consume only the current or just completed corona pass. An off
        // phase must not inherit the previous list when no coronas are drawn.
        if (frame - sirenFrame <= 1u)
        {
            std::sort(sirenQuads.begin(), sirenQuads.end(), [&](const auto& a, const auto& b) {
                return distance2(a.sprite.Position, out.EyePosition) < distance2(b.sprite.Position, out.EyePosition);
            });
            for (const auto& q : sirenQuads)
            {
                if (fx.Particles >= 56) break;
                Sprites::Add(out,q.sprite,0.f,0.f,q.toward);
            }
        }
        sirenQuads.clear();
        for (const auto& emitter : emitters)
        {
            if (fx.Particles >= 56) break;
            Protocol::Sprite flash{};
            if (Protocol::EmergencySprite(emitter.xyz,lights,{fx.Particle,fx.Particles},flash))
                Sprites::Add(out,flash,0.f,0.f,0.12f);
        }
        std::sort(spriteDraws.begin(),spriteDraws.end(),[&](const auto& a, const auto& b) {
            const auto weight=[&](const auto& s) {
                return std::abs(s.Opacity)*s.Radius*s.Radius/(1.f+distance2(s.Position,out.EyePosition));
            };
            return weight(a.effect)<weight(b.effect);
        });
        uint32_t billboardCount = 0;
        for (auto it = spriteDraws.rbegin(); it != spriteDraws.rend(); ++it)
        {
            const auto& s = it->effect;
            if (distance2(s.Position,out.EyePosition) > 85.f*85.f) continue;
            if (link.shared && billboardCount < Protocol::MaxBillboards)
            {
                const uint32_t idx = billboardCount++;
                auto& b = link.shared->Billboards[idx];
                b = s;
                BindEffectTexture(idx,{it->d3dTex,it->texW,it->texH},Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions));
            }
            if ((s.Flags & Protocol::BillboardFlags::Triangle) || fx.Particles >= 56 || distance2(s.Position,out.EyePosition) > 60.f*60.f) continue;
            bool duplicate = false;
            for (uint32_t j = 0; j < fx.Particles; ++j)
                duplicate |= distance2(s.Position,fx.Particle[j].Position) < 0.01f*s.Radius*s.Radius;
            if (!duplicate)
            {
                Protocol::Sprite particle{};
                std::copy_n(s.Position,3,particle.Position);
                std::copy_n(s.Color,3,particle.Color);
                particle.Radius = s.Radius;
                particle.Opacity = s.Opacity;
                Sprites::Add(out,particle,s.Size[0],s.Size[1]);
            }
        }
        // The camera uses depth-tested, directional apertures. Retain the
        // original projection sprites for secondary rays around the vehicle.
        const bool cameraLamps = link.shared && Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions);
        if (cameraLamps)
        {
            for (const auto& aperture : apertures)
            {
                Protocol::Billboard pair[2]{};
                const unsigned count = Protocol::HeadlightSprites(aperture,out.EyePosition,pair);
                if (billboardCount+count > Protocol::MaxBillboards) break;
                for (unsigned j=0; j<count; ++j)
                {
                    link.shared->Billboards[billboardCount] = pair[j];
                    BindEffectTexture(billboardCount++,{},false);
                }
            }
        }
        DistantTraffic::Append(out,billboardCount);
        if (link.shared) link.shared->BillboardCount = billboardCount;
        const auto captured = fx.Particles;
        capturedSpriteCount = captured;
        const auto append = [&](const Protocol::Sprite& sprite, bool secondaryOnly = false) {
            if (fx.Distant >= 128) return;
            const float dx = sprite.Position[0]-out.EyePosition[0], dy = sprite.Position[1]-out.EyePosition[1];
            if (!(dx*dx + dy*dy > 55.f*55.f && dx*dx + dy*dy < 500.f*500.f)) return;
            Sprites::AddDistant(out,sprite,secondaryOnly);
        };
        for (const auto& source : submitted)
        {
            constexpr auto fire = rage::LF_TRAFFIC | rage::LF_MAP;
            const bool particle = (source.mFlags & fire) == fire && !(source.mFlags & rage::LF_VEHICLE);
            if (particle ? fx.Particles >= 64 : (!(source.mFlags & rage::LF_VEHICLE) ||
                source.mType != rage::LT_SPOT || fx.Distant >= 32)) continue;
            Protocol::Light light{};
            if (!ConvertLight(&source,light) || Protocol::IsBrakeProjection(light)) continue;
            Protocol::Sprite s{};
            std::copy_n(light.Position,3,s.Position);
            std::copy_n(light.Color,3,s.Color);
            if (particle)
            {
                s.Radius = std::clamp(source.mRadius * 0.085f,0.12f,2.4f);
                bool covered = false;
                for (uint32_t j = 0; j < captured; ++j)
                    covered |= distance2(s.Position,fx.Particle[j].Position) < s.Radius*s.Radius;
                if (covered) continue;
                s.Opacity = 0.42f;
                Sprites::Add(out,s);
            }
            else
            {
                s.Radius = 0.26f;
                s.Opacity = 0.65f;
                append(s,cameraLamps);
            }
        }
        std::lock_guard lock(coronaLock);
        if (GetTickCount64() - coronaTime < 150)
            for (unsigned i = 0; i < coronaCount; ++i) append(coronas[i]);
    }

    struct NamedSource { float xyz[3]; uint32_t key; uint64_t time; };
    std::mutex namesMutex;
    std::array<NamedSource,64> namedSources{};
    uintptr_t sectionArray = 0, sectionIndex = 0;

    uint32_t NameKey(const char* name, uint32_t hash = 2166136261u)
    {
        for (; *name; ++name)
            hash = (hash ^ uint32_t(std::tolower(static_cast<unsigned char>(*name)))) * 16777619u;
        return hash;
    }

#include "dxrsceneeditor.inl"

    void RecordCutLight(SafetyHookContext& regs) noexcept
    {
        if (!reflectionsEnabled.load() || !pszCurrentCutsceneName) return;
        const auto section = Read<uint32_t>(sectionIndex);
        if (section >= 256 || regs.esi > 0x100000) return;
        const auto base = Read<uintptr_t>(sectionArray + section*4);
        char scene[33]{}, label[33]{};
        NamedSource sample{};
        if (!base || !Copy(scene,uintptr_t(pszCurrentCutsceneName),32) || !*scene ||
            !Copy(label,base + regs.esi + 4,32) || !*label ||
            !Copy(sample.xyz,Read<uintptr_t>(regs.esp + 20),12)) return;
        sample.key = 1u + NameKey(label,NameKey("/",NameKey(scene))) % 0xffffffu;
        sample.time = GetTickCount64();
        std::lock_guard lock(namesMutex);
        auto* slot = &namedSources.front();
        for (auto& s : namedSources)
        {
            if (s.key == sample.key) { slot = &s; break; }
            if (s.time < slot->time) slot = &s;
        }
        *slot = sample;
    }

    // The light draw precedes DXR. Only hand off stable exterior fills from
    // the immediately preceding local lighting pass, within its unfaded range.
    bool CanTraceContact(const Protocol::Light& light, uint32_t frame)
    {
        namespace F = Protocol::LightFlags;
        const auto* packet = link.shared;
        if (!packet || !helperReady.load() || packet->Result != Protocol::Status::Ready ||
            !packet->FrameSerial || packet->LocalShadowSerial != packet->FrameSerial ||
            packet->Frame.FrameIndex + 1 != frame)
            return false;
        static auto local = FusionFixSettings.GetRef("PREF_RT_LOCAL_SHADOWS");
        static auto reservoirs = FusionFixSettings.GetRef("PREF_RT_RESTIR");
        if (!(local && local->get()) && !(reservoirs && reservoirs->get())) return false;
        const auto& prev = packet->Frame;
        const Vector eye{prev.EyePosition[0], prev.EyePosition[1], prev.EyePosition[2]};
        const Vector pos{light.Position[0], light.Position[1], light.Position[2]};
        const float radius = 1.f / light.InverseRadius;
        if (std::sqrt(Dot(pos-eye,pos-eye)) + radius > 35.f || FrameHistory::IsCameraCut()) return false;
        bool found = false;
        for (uint32_t i = 0; i < prev.LightCount && i < Protocol::MaxLights; ++i)
        {
            const auto& old = prev.Lights[i];
            if ((old.Flags & F::OutdoorFill) && old.InverseRadius == light.InverseRadius &&
                !std::memcmp(old.Position, light.Position, sizeof(light.Position)))
            {
                found = true;
                break;
            }
        }
        if (!found) return false;

        // LocalOcclusion has two slots per receiver. Reserve at most two
        // intersecting volumes and leave the native fallback on for the rest.
        unsigned count = 0, overlaps = 0;
        for (const auto& other : drawnLights)
        {
            if (!(other.Flags & F::DxrContact)) continue;
            if (++count >= Protocol::MaxLights) return false;
            const Vector delta = pos - Vector{other.Position[0], other.Position[1], other.Position[2]};
            const float reach = radius + 1.f / other.InverseRadius;
            if (Dot(delta,delta) < reach*reach && ++overlaps >= 2) return false;
        }
        return true;
    }

    // CE component slots 50..57. Place each live lamp in the same chassis
    // transform as the geometry, even when skeleton updates lag the entity.
    void CollectVehicleLamps(const Candidate& car, uintptr_t model,
        const std::vector<std::shared_ptr<const Mesh>>& meshes, Snapshot& scene)
    {
        if (!model || !SceneCEBase()) return;
        auto components = Read<uintptr_t>(model+0xCC);
        auto frag = Read<uintptr_t>(car.entity+0xDC4);
        auto cache = frag ? Read<uintptr_t>(frag+0x64) : 0;
        auto skel = cache ? Read<uintptr_t>(cache+0x160) : 0;
        if (!skel || !components) return;
        auto world = Read<uintptr_t>(skel+0x14);
        auto count = Read<uint32_t>(skel+0x10);
        int32_t bones[8]{};
        float root[4][4]{};
        if (!world || !count || count > 192 || !Copy(root,world,sizeof(root)) ||
            !Copy(bones,components+50*sizeof(int32_t),sizeof(bones))) return;
        VehicleLamps lamps{};
        lamps.ownerKey = VehicleBeamHistoryKey(uint32_t(car.entity));
        // Cache the local projection plane per drawable. Multiple cars of
        // the same model share it regardless of their position or heading.
        struct Fit { uint64_t signature = 0; float clearance[2]{}; unsigned fitted = 0; };
        static std::unordered_map<uint16_t,Fit> fits;
        auto& fit = fits[car.model];
        uint64_t signature = model;
        for (const auto& m : meshes) signature = signature*16777619u ^ m->id;
        if (fit.signature != signature) fit = Fit{signature};
        float clearance = 0.f;
        for (unsigned i=0; i<8; ++i)
        {
            Vector pos;
            if (bones[i] <= 0 || uint32_t(bones[i]) >= count ||
                !Copy(&pos,world+size_t(bones[i])*0x40+0x30,sizeof(pos)) || !(Dot(pos,pos)>0.f)) continue;
            const Vector delta = pos-Vector{root[3][0],root[3][1],root[3][2]};
            if (!(Dot(delta,delta)<144.f)) continue;
            float local[3]{}, placed[3]{};
            for (int j=0; j<3; ++j) local[j] = Dot(delta,{root[j][0],root[j][1],root[j][2]});
            if (i < 2 && lamps.ownerKey)
            {
                if (!(fit.fitted & (1u<<i)))
                {
                    const VehicleLamps::Point lens{local[0],local[1],local[2]};
                    for (const auto& m : meshes)
                    {
                        // Controlled bulbs also participate in opaque shadow queries.
                        if (!(m->materialFlags & Protocol::InstanceFlags::VehicleLamp) &&
                            (m->emissive || m->decal || m->storefront || m->cutout ||
                             (m->materialFlags & Protocol::InstanceFlags::ThinGlass))) continue;
                        fit.clearance[i] = (std::max)(fit.clearance[i],Protocol::FrontBeamClearance(lens,m->positions));
                    }
                    fit.fitted |= 1u<<i;
                }
                clearance = (std::max)(clearance,fit.clearance[i]);
            }
            for (int j=0; j<3; ++j)
            {
                const auto& r = car.placement.rows[j];
                placed[j] = r[0]*local[0]+r[1]*local[1]+r[2]*local[2]+r[3];
            }
            lamps.positions[i] = {placed[0],placed[1],placed[2]};
            lamps.valid |= 1u<<i;
        }
        // Shift both apertures together along the chassis, never down
        // the tilted beam. Preserve lens spacing and the visible emitters.
        const auto& r = car.placement.rows;
        lamps.frontOffset = {r[0][1]*clearance,r[1][1]*clearance,r[2][1]*clearance};
        if (lamps.valid) scene.lamps.push_back(lamps);
    }

    void FillLights(Protocol::FrameData& out, const Snapshot* snapshot)
    {
        // Preserve the main view's drawn lights before adding off-screen sources.
        if (drawnLightFrame != out.FrameIndex)
            drawnLights.clear();
        const size_t drawn = drawnLights.size();
        const uint32_t enclosed = snapshot && out.InteriorFactor >= 0.99f &&
            Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions) ? snapshot->enclosedInterior : 0;
        static std::vector<Protocol::Light> lights;
        lights.assign(drawnLights.begin(), drawnLights.end());
        static const std::vector<rage::CLightSource> empty;
        const bool matched = HasSubmission(out.FrameIndex);
        const auto& submitted = matched ? renderedScene.lights : empty;
        const auto& flashes = renderedScene.flashes;
        const unsigned flashCount = matched ? flashes.count : 0;
        const auto isFlash = [&](const Protocol::Light& light)
        {
            namespace F = Protocol::LightFlags;
            constexpr auto vehicleFill = F::Vehicle | F::Fill;
            if ((light.Flags & (vehicleFill | F::Spot)) != vehicleFill) return false;
            for (unsigned i = 0; i < flashCount; ++i)
            {
                const float dx = light.Position[0] - flashes.positions[i][0], dy = light.Position[1] - flashes.positions[i][1];
                const float dz = light.Position[2] - flashes.positions[i][2];
                if (dx*dx + dy*dy + dz*dz < 0.02f * 0.02f) return true;
            }
            return false;
        };
        // Keep the draw's final intensity and cone for matching sources.
        auto sameSource = [](const Protocol::Light& a, const Protocol::Light& b)
        {
            // The submission can still carry the preceding pose of a moving lamp.
            // Keep the deferred draw once per vehicle generation and beam channel.
            // Separate left/right lamps can share a position, especially at rest.
            namespace F = Protocol::LightFlags;
            constexpr auto beam = F::Vehicle | F::Spot;
            if ((a.Flags & (beam | F::Fill)) == beam && (b.Flags & (beam | F::Fill)) == beam &&
                a.Pad[0] != 0.f && b.Pad[0] != 0.f)
            {
                // Native front and rear beams can reuse car or car+1.
                return a.Pad[0] == b.Pad[0] &&
                    a.Direction[0]*b.Direction[0] + a.Direction[1]*b.Direction[1] + a.Direction[2]*b.Direction[2] > 0.f;
            }
            return a.Position[0] == b.Position[0] && a.Position[1] == b.Position[1] && a.Position[2] == b.Position[2] &&
                a.InverseRadius == b.InverseRadius && ((a.Flags ^ b.Flags) & ~(F::Window | F::DxrContact | F::VolumeMask)) == 0 &&
                (!(a.Flags & Protocol::LightFlags::Spot) ||
                    (a.Direction[0] == b.Direction[0] && a.Direction[1] == b.Direction[1] && a.Direction[2] == b.Direction[2]));
        };
        for (const auto& source : submitted)
        {
            if (lights.size() >= 1024) break;
            if (!(source.mFlags & (rage::LF_MAP | rage::LF_VEHICLE | rage::LF_TRAFFIC)))
                continue;
            Protocol::Light light{};
            // Keep every light actually drawn by the game. In a closed room
            // supplement that list only from the active room.
            const bool local = enclosed ?
                (source.mFlags & rage::LF_INTERIOR) && source.mInteriorIndex == int32_t(enclosed) &&
                    source.mRoomIndex == snapshot->enclosedRoom :
                (source.mFlags & rage::LF_EXTERIOR) != 0;
            if (!ConvertLight(&source, light) || (!local && !isFlash(light)) ||
                std::ranges::any_of(lights, [&](const auto& existing) { return sameSource(light, existing); }))
                continue;
            if ((source.mFlags & rage::LF_VEHICLE) && source.mRadius >= 8.0f && source.mProjTexHash)
                light.HalfSpacing = headlightSpacing;
            lights.push_back(light);
        }
        unsigned emergency = 0;
        if (flashCount)
            for (auto& light : lights)
                if (isFlash(light))
                {
                    light.Flags &= ~(Protocol::LightFlags::Fill | Protocol::LightFlags::Lamp);
                    // The raised fill illuminates the scene. The visible flashes
                    // come from the individual corona submissions in FillSprites.
                    light.Flags |= Protocol::LightFlags::Emergency;
                    light.HalfSpacing = 0.0f;
                    ++emergency;
                }
        static std::vector<Protocol::Light> apertures;
        apertures.clear();
        if (Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions))
            for (auto& light : lights)
                if (light.Flags & Protocol::LightFlags::Vehicle)
                    apertures.push_back(snapshot ? Protocol::BindVehicleLamps(light,snapshot->lamps) : light);
        FillSprites(out,submitted,apertures,lights,matched && emergency ?
            std::span<const SirenPosition>(renderedScene.emitters) : std::span<const SirenPosition>{});
        out.PostFxGrade[3] = screenFadeAlpha.load(std::memory_order_relaxed);
        out.PostFxScreen[3] = damageVignette.load(std::memory_order_relaxed);
        if (const auto key = cinematicKey.load())
        {
            namespace F = Protocol::LightFlags;
            std::lock_guard lock(namesMutex);
            const auto now = GetTickCount64();
            for (auto& light : lights)
                if (!(light.Flags & (F::Emergency | F::Vehicle | F::Fill | F::Lamp)))
                {
                    light.Flags |= F::Cinematic;
                    light.Pad[0] = float(key);
                    float best = 0.01f;
                    for (const auto& s : namedSources)
                    {
                        if (!s.key || now-s.time>120) continue;
                        const float x=s.xyz[0]-light.Position[0], y=s.xyz[1]-light.Position[1], z=s.xyz[2]-light.Position[2];
                        const float d=x*x+y*y+z*z;
                        if (d<best) { best=d; light.Pad[0]=float(s.key); }
                    }
                }
        }
        ApplyLightRules(out,lights);
        for (auto& light : lights) Protocol::SetLightProperties(light);
        out.LightCount = uint32_t((std::min)(lights.size(), size_t(Protocol::MaxLights)));
        static uint64_t nextLightLog = 0;
        if (debugSceneLog && GetTickCount64() >= nextLightLog)
        {
            FusionLog::Write("RayTracing", "Lights", "drawn %zu, submitted %zu, merged %zu, sent %u, emergency %u of %u positions, camera %u list %u matched %llu fallback %llu\n",
                drawn, submitted.size(), lights.size(), out.LightCount, emergency, flashCount,
                out.FrameIndex, renderedFrame, matchedFrames, unmatchedFrames);
            nextLightLog = GetTickCount64() + 3000;
        }
        // At the budget boundary a small camera movement can swap two
        // almost equal lights every frame. Remember only selection keys.
        // Never carry an old colour, pose or a missing light into a frame.
        static std::array<uint64_t,Protocol::MaxLights> selected{};
        static uint32_t previousFrame = 0, previousEpoch = 0;
        static bool previousOverflow = false;
        const bool continuous = previousOverflow && previousFrame+1u == out.FrameIndex && previousEpoch == link.sceneEpoch &&
            (out.Flags & Protocol::ReflectionFlags::HistoryValid);
        previousEpoch = link.sceneEpoch;
        previousFrame = out.FrameIndex;
        if (lights.size() <= Protocol::MaxLights)
        {
            previousOverflow = false;
            std::copy(lights.begin(), lights.end(), out.Lights);
            return;
        }
        std::array<PriorityFrustum, 2> glass;
        Vector eye{ out.EyePosition[0], out.EyePosition[1], out.EyePosition[2] };
        {
            std::lock_guard cameraLock(priorityCameraMutex);
            glass = priorityReflections;
        }
        const auto camera = MakePriorityCamera(out);
        auto identity = [](const Protocol::Light& l) -> uint64_t
        {
            namespace F = Protocol::LightFlags;
            if (l.Flags & F::Emergency) return 0;
            uint64_t key = 1u | ((l.Flags & (F::Spot | F::Vehicle | F::FixedSource | F::Cinematic | F::Fill)) << 1u);
            const auto mix = [&](float x) { key = (key ^ std::bit_cast<uint32_t>(x)) * 1099511628211ull; };
            if (l.Flags & (F::Vehicle | F::Cinematic))
            {
                if (!l.Pad[0]) return 0;
                mix(l.Pad[0]);
            }
            else
            {
                for (float v : l.Position) mix(v);
                if (l.Flags & F::Spot) for (float v : l.Direction) mix(v);
                mix(l.InverseRadius);
            }
            return key;
        };
        const bool budgetWindows=out.Fx.Debug==21u && Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions) &&
            !(currentRasterOptions & Protocol::RasterDisable::FarEmitters) && camera.frustum.count;
        auto score = [&](const Protocol::Light& l)
        {
            const float x = eye.x - l.Position[0], y = eye.y - l.Position[1], z = eye.z - l.Position[2];
            const float d2 = x*x + y*y + z*z;
            const float power = (std::max)({l.Color[0], l.Color[1], l.Color[2]});
            float weight = (l.Flags & Protocol::LightFlags::Emergency) ? 4.0f : 1.0f;
            if (l.Flags & Protocol::LightFlags::Spot)
            {
                const float cosine = (x*l.Direction[0] + y*l.Direction[1] + z*l.Direction[2]) / std::sqrt(d2 + 0.01f);
                weight *= 0.5f + 0.5f * std::clamp((cosine - l.OuterCos) * 4.0f, 0.0f, 1.0f);
            }
            const float r = 1.0f / (std::max)(l.InverseRadius, 0.001f);
            const auto& p = l.Position;
            const WorldBox bounds{ {p[0]-r, p[1]-r, p[2]-r}, {p[0]+r, p[1]+r, p[2]+r} };
            const bool visible=bounds.Intersects(camera.frustum);
            const bool reflected=std::ranges::any_of(glass,[&](const auto& plane) { return bounds.Intersects(plane); });
            if (visible) weight *= 1.25f;
            if (reflected) weight *= 1.6f;
            // Provisional outdoor point fills are matched to actual panes
            // after admission. Only break overflow ties in favour of local
            // receivers. Preserve camera and planar reflection coverage.
            if (budgetWindows && !visible && !reflected && (l.Flags & Protocol::LightFlags::Window))
            {
                const float gap=std::abs(z)-r;
                weight*=1.f-0.8f*std::clamp((gap-12.f)/24.f,0.f,1.f);
            }
            return weight * std::sqrt((std::max)(power, 0.0f)) / (1.0f + d2 * l.InverseRadius * l.InverseRadius);
        };
        static std::vector<std::pair<float, size_t>> ranked;
        ranked.clear();
        ranked.reserve(lights.size());
        for (size_t i = 0; i < lights.size(); ++i)
        {
            const auto& light = lights[i];
            float s = score(light);
            if (continuous)
            {
                const auto key = identity(light);
                if (key && std::binary_search(selected.begin(),selected.end(),key)) s *= 1.15f;
            }
            if (light.Flags & Protocol::LightFlags::DxrContact) s = FLT_MAX;
            else if ((light.Flags & Protocol::LightFlags::FixedSource) && Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions))
            {
                const Vector delta = eye-Vector{light.Position[0],light.Position[1],light.Position[2]};
                const float d2 = Dot(delta,delta);
                if (d2 < 40.f*40.f) s = 1.e6f/(1.f+d2);
            }
            ranked.emplace_back(std::isfinite(s) ? -s : 0.0f, i);
        }
        std::partial_sort(ranked.begin(), ranked.begin() + Protocol::MaxLights, ranked.end());
        for (size_t i = 0; i < Protocol::MaxLights; ++i)
        {
            out.Lights[i] = lights[ranked[i].second];
            selected[i] = identity(out.Lights[i]);
        }
        std::sort(selected.begin(),selected.end());
        previousOverflow = true;
    }

    void ResetCollectedScene()
    {
        cache.clear();
        wheelCache.clear();
        pedDynamicIds.clear();
        lastPosePriority.clear();
        nextPosePriority.clear();
        staticCache = {};
        horizonSectors.clear();
        {
            std::lock_guard lock(farHorizonMutex);
            farHorizonData.vertices.clear();
            farHorizonData.indices.clear();
            farHorizonData.lastBuild = 0;
            ++farHorizonData.serial;
        }
        cacheUsage = {};
        {
            std::lock_guard lock(lightMutex);
            fireCount = 0;
        }
        {
            std::lock_guard lock(priorityCameraMutex);
            priorityReflections = {};
            priorityCasters.clear();
        }
        auto empty = std::make_shared<Snapshot>();
        empty->sceneEpoch = ++sceneEpoch;
        published.store(std::move(empty));
    }

    struct MirrorInset
    {
        const CarMirrorGlass* glass;
        std::shared_ptr<const Mesh> mesh;
        uint8_t bone;
    };

    // Match the fitted planes against the loaded drawable once per model.
    // Replacements without a matching glass patch keep their own material.
    void AddMirrors(const Candidate& car, uintptr_t modelInfo, const std::vector<std::shared_ptr<const Mesh>>& meshes,
        const std::vector<SkinMatrix>* bones, bool driver, Snapshot& scene, Stats& stats)
    {
        if (!modelInfo || meshes.empty() || car.distanceSquared > CloseTextureRadiusSquared) return;
        struct Layout { uint64_t signature = 0; std::vector<MirrorInset> insets; };
        static std::unordered_map<uint32_t,Layout> layouts;
        const auto hash = Read<uint32_t>(modelInfo+0x3c);
        auto& layout = layouts[hash];
        uint64_t signature = 1;
        for (const auto& m : meshes) signature = signature*16777619u ^ m->id;
        if (signature != layout.signature)
        {
            layout.signature = signature;
            layout.insets.clear();
            for (const auto& glass : CarMirrorTable)
            {
                if (glass.model != hash || glass.corners < 3 || glass.corners > 8) continue;
                unsigned matches = 0;
                float closest = 1.f;
                uint8_t bone = 255;
                for (const auto& m : meshes)
                {
                    if (m->emissive || (m->materialFlags & Protocol::InstanceFlags::ThinGlass)) continue;
                    for (size_t i=0; i<m->positions.size(); ++i)
                    {
                        const auto& p = m->positions[i];
                        float x = p[0]-glass.centre[0], y = p[1]-glass.centre[1], z = p[2]-glass.centre[2];
                        const auto project = [&](const float* a) { return x*a[0]+y*a[1]+z*a[2]; };
                        float d = std::abs(project(glass.normal));
                        if (d > 0.008f) continue;
                        const auto inside = [&](const float* a) {
                            return std::abs(project(a)) <= 1.12f*(a[0]*a[0]+a[1]*a[1]+a[2]*a[2]);
                        };
                        if (!inside(glass.right) || !inside(glass.up)) continue;
                        ++matches;
                        if (d >= closest || i >= m->skin.size()) continue;
                        closest = d;
                        const auto& v = m->skin[i];
                        const auto strongest = std::max_element(v.weights,v.weights+4);
                        bone = v.bones[strongest-v.weights];
                    }
                }
                if (matches < 3) continue;
                auto mesh = std::make_shared<Mesh>();
                mesh->id = ++nextMeshId;
                mesh->reflector = true;
                for (uint32_t i=0; i<glass.corners; ++i)
                {
                    mesh->positions.push_back({glass.outline[i][0],glass.outline[i][1],0.f});
                    if (i >= 2) mesh->indices.insert(mesh->indices.end(),{0u,i-1u,i});
                }
                layout.insets.push_back({&glass,std::move(mesh),bone});
            }
        }
        if (layout.insets.empty()) return;
        float eye[3]{};
        Cam camera = 0;
        if (driver) Natives::GetRootCam(&camera);
        if (camera)
        {
            float world[3]{};
            Natives::GetCamPos(camera, &world[0], &world[1], &world[2]);
            for (int r = 0; r < 3; ++r)
            {
                const auto& row = car.placement.rows[r];
                for (int j = 0; j < 3; ++j) eye[j] += (world[r] - row[3]) * row[j];
            }
        }
        for (const auto& inset : layout.insets)
        {
            if (scene.instances.size() >= Protocol::MaxInstances) break;
            const auto& glass = *inset.glass;
            const auto* pose = bones && inset.bone < bones->size() ? &(*bones)[inset.bone] : nullptr;
            Instance item{};
            item.mesh = inset.mesh;
            item.modelIndex = car.model;
            item.flags = car.flags;
            item.owner = car.entity;
            // The inset vertices lie at z=0. Keep coverage and lift on the
            // physical glass while column 2 steers the outgoing ray.
            float aimed[3], centre[3];
            CarMirrors::Aim(glass, camera ? eye : nullptr, aimed);
            if (camera)
                item.reflectorOptics = RenderScene::PackReflectorOptics(CarMirrors::ViewScale(), CarMirrors::RimClearance());
            const float lift = glass.kind == 2 ? CarMirrors::GlassClearance() : 0.002f;
            for (int j = 0; j < 3; ++j) centre[j] = glass.centre[j] + lift * glass.normal[j];
            const float* axes[] = {glass.right,glass.up,aimed,centre};
            for (int c=0; c<4; ++c)
            {
                float v[3]{};
                for (int k=0; k<3; ++k)
                {
                    v[k] = axes[c][k];
                    if (pose)
                        v[k] = axes[c][0]*pose->m[0][k] + axes[c][1]*pose->m[1][k] +
                            axes[c][2]*pose->m[2][k] + (c == 3 ? pose->m[3][k] : 0.f);
                }
                for (int r=0; r<3; ++r)
                {
                    const auto& a = car.placement.rows[r];
                    item.objectToWorld[r][c] = a[0]*v[0]+a[1]*v[1]+a[2]*v[2]+(c == 3 ? a[3] : 0.f);
                }
            }
            float length2 = 0.f;
            for (auto& row : item.objectToWorld)
                length2 += row[2]*row[2];
            if (!(length2 > 0.5f)) continue;
            stats.triangles += item.mesh->indices.size()/3;
            scene.instances.push_back(std::move(item));
        }
    }

    // Complete Edition layouts and the distinction between room zero and
    // an unloaded interior are documented in tools/ce_interior_portals.md.
    // Unknown layouts and disagreeing player/camera contexts keep the city.
    uint32_t EnclosedInterior(const PriorityCamera& camera, uintptr_t ped, int& enclosedRoom)
    {
        namespace IV = GtaIV::InteriorVisibility;
        if (!camera.independent || !camera.interior || !ped || cinematicKey.load()) return 0;
        const auto base = SceneCEBase();
        if (!base) return 0;
        const auto object = Read<uintptr_t>(base+0xeb41a4);
        const int room = Read<int>(base+0xc3b110);
        if (!object || room <= 0 || room >= 63 || Read<uintptr_t>(ped+0xb0) != object ||
            Read<int>(ped+0xb8) != room || !Read<uint8_t>(object+0x73)) return 0;

        const auto pool = Read<uintptr_t>(base+0xefb214);
        uint32_t layout[4];
        if (!Copy(layout,pool,sizeof(layout)) || !layout[0] || !layout[1] || layout[3] != 0x160u ||
            object < layout[0] || (object-layout[0])%layout[3]) return 0;
        const auto slot = (object-layout[0])/layout[3];
        uint8_t generation;
        if (slot >= layout[2] || slot > 0x7fffu || !Copy(&generation,layout[1]+slot,1) || (generation&0x80)) return 0;
        const uint32_t handle = (slot<<8) | generation;
        const auto model = Read<uint16_t>(object+0x2e);
        if (!handle || !model || model >= ModelCount) return 0;
        const auto info = EntityClass::ModelInfo(model);
        const auto descriptor = Read<uintptr_t>(info+0x70);
        const auto rooms = Read<int>(descriptor+8);
        const auto count = Read<uint32_t>(descriptor+12);
        const auto world = Read<uintptr_t>(object+0x80);
        const auto definitions = Read<uintptr_t>(base+0xc4578c);
        uint32_t first;
        std::array<IV::Portal,32> portals;
        if (rooms <= room || rooms > 63 || !count || count > portals.size() ||
            count != Read<uint16_t>(object+0x84) || !world || !definitions ||
            !Copy(&first,descriptor+0x1c,sizeof(first)) || first > 65535) return 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto def = definitions+(first+i)*0x60u;
            auto& p = portals[i];
            if (!Copy(&p.a,def+0x40,4) || !Copy(&p.b,def+0x44,4) ||
                !Copy(&p.corners,world+i*0x60u,sizeof(p.corners))) return 0;
        }
        const IV::Point eye{camera.eye.x,camera.eye.y,camera.eye.z};
        std::array<IV::Plane,5> view{};
        for (size_t i = 0; i < camera.frustum.count; ++i)
        {
            const auto& plane = camera.frustum.planes[i];
            view[i] = {{plane.normal.x,plane.normal.y,plane.normal.z},plane.offset};
        }
        if (!IV::Enclosed(eye,room,rooms,{portals.data(),count},{view.data(),camera.frustum.count},
            staticCache.enclosedInterior == handle)) return 0;
        enclosedRoom = room;
        return handle;
    }

    void Collect(uint64_t now, const float centre[3], uintptr_t playerPed)
    {
        static const CpuScopes::Id collectId("DXR.Collect");
        const CpuScopes::Scope collectScope(collectId);
        static uint32_t sequence = 0;
        if (SceneCEBase() && Natives::HasCutsceneLoaded() && !Natives::HasCutsceneFinished())
        {
            if (!cinematicKey.load()) sequence = sequence % 65534u + 1u;
            cinematicKey.store((sequence << 8) | (uint32_t(Natives::GetCutsceneSectionPlaying()) & 255u));
        }
        else cinematicKey.store(0);
        {
            const float fade = Natives::IsScreenFadedOut() ? 1.0f
                : std::clamp(float(Natives::GetScreenFadeAlpha()) / 255.0f, 0.0f, 1.0f);
            screenFadeAlpha.store(fade, std::memory_order_relaxed);
            float vig = 0.0f;
            if (CPlayer::getLocalPlayerPed)
            {
                if (const auto ped = CPlayer::getLocalPlayerPed(); ped > 0x10000)
                {
                    if (auto* pool = CPed::GetPedPool())
                    {
                        uint32_t hp = 200;
                        Natives::GetCharHealth(pool->GetIndex(reinterpret_cast<void*>(ped)), &hp);
                        if (hp > 100 && hp < 140)
                            vig = std::clamp(float(140 - hp) / 40.0f, 0.0f, 1.0f) * 0.45f;
                    }
                }
            }
            damageVignette.store(vig, std::memory_order_relaxed);
        }
        const float radius = activeRadius.load();
        const bool includeBuildings = traceBuildings.load(std::memory_order_relaxed);
        const float dxC = centre[0] - staticCache.centre[0];
        const float dyC = centre[1] - staticCache.centre[1];
        const float dzC = centre[2] - staticCache.centre[2];
        static std::shared_ptr<const SceneRules> previousRules;
        static int previousHour = -1;
        const auto rules=sceneRules.load();
        const int hourNow=CClock::ms_nGameClockHours ? CClock::GetHours() : 0;
        const bool rulesChanged=previousRules!=rules || (hourNow!=previousHour && rules && !rules->empty());
        previousRules=rules;
        previousHour=hourNow;
        PriorityCamera camera;
        std::vector<CasterRegion> casters;
        {
            std::lock_guard lock(priorityCameraMutex);
            camera = priorityCamera;
            if (camera.adaptive) casters = priorityCasters;
        }
        int enclosedRoom = 0;
        const uint32_t enclosed = includeBuildings ? EnclosedInterior(camera,playerPed,enclosedRoom) : 0;
        const bool enclosureChanged = staticCache.enclosedInterior != enclosed;
        const auto game = SceneCEBase();
        GtaIV::BuildingSwaps::Table swaps{};
        const bool swapsChanged = includeBuildings && game && Copy(&swaps,game+0xdd9110,sizeof(swaps)) &&
            staticCache.swaps.Update(swaps,[](uint32_t entity) { return Read<uint32_t>(entity+0x4c); });
        if (debugSceneLog && swapsChanged)
            FusionLog::Write("RayTracing","Buildings","Model swap table changed, revision %u\n",staticCache.swaps.revision);
        const bool refreshStatic = rulesChanged || !staticCache.valid || swapsChanged || enclosureChanged ||
            staticCache.includeBuildings != includeBuildings ||
            (now - staticCache.lastRefresh >= 500) ||
            (dxC * dxC + dyC * dyC + dzC * dzC > 12.0f * 12.0f) ||
            (std::abs(radius - staticCache.radius) > 0.5f);

        if (refreshStatic)
        {
            {
                std::lock_guard lock(additiveMutex);
                std::erase_if(observedAdditive, [now](const auto& pair) { return now > pair.second.seen + 30000; });
                collectedAdditive = observedAdditive;
            }
            additiveModels.clear();
            for (const auto& entry : collectedAdditive)
                additiveModels.insert(static_cast<uint16_t>(entry.first >> 48));
            std::erase_if(cache, [&](const auto& entry)
            {
                // A pause can outlast the eviction timer. Give meshes in the
                // last active snapshot one refresh to prove they are still used.
                if (now - entry.second.lastUsed < UnusedLifetime ||
                    (staticCache.valid && entry.second.lastUsed >= staticCache.lastRefresh))
                    return false;
                if (entry.second.mesh)
                    cacheUsage.Remove(entry.first.Bytes(), entry.second.actor);
                return true;
            });
        }
        std::erase_if(pedDynamicIds, [&](const auto& entry)
        {
            return now - entry.second.lastUsed >= UnusedLifetime;
        });
        Stats stats;
        std::vector<Candidate> candidates;
        // Main-thread scratch. Never reuse model pointers across collections:
        // streaming can replace a drawable even when the model index is stable.
        static std::vector<Candidate> staticCandidates;
        staticCandidates.clear();
        static std::vector<Candidate> farCandidates;
        farCandidates.clear();
        static std::array<Model, ModelCount> models{};
        std::bitset<ModelCount> seenModels;
        const bool independentView = radius > 250.0f;
        // Extrapolate the last two camera samples by 0.8 seconds. Ignore
        // teleports and clamp the extra working set on fast vehicles.
        float predicted[] = {centre[0],centre[1],centre[2]};
        std::vector<Candidate> prefetch;
        bool movingView = false;
        if (refreshStatic && staticCache.valid && camera.frustum.count && now > staticCache.lastRefresh)
        {
            const Vector delta = camera.eye-staticCache.eye;
            const float length = std::sqrt(Dot(delta,delta));
            if (length > 1.f && length < 64.f)
            {
                const auto scale = (std::min)(64.f/length,800.f/float(now-staticCache.lastRefresh));
                predicted[0] += delta.x*scale;
                predicted[1] += delta.y*scale;
                predicted[2] += delta.z*scale;
                movingView = true;
            }
        }
        // Bridge the gap to the native distant traffic fade. Only the
        // independent camera needs the additional visible pool vehicles.
        const auto ce = camera.independent ? SceneCEBase() : 0;
        const float fadeEnd = ce ? Read<float>(ce+0xc56444) : 0.f;
        const float vehicleRadius = (std::min)(radius,fadeEnd >= 100.f && fadeEnd <= 600.f ? fadeEnd : 325.f);
        const float nonBuildingRadius = (std::min)(radius, 100.0f);
        const float decalRadius = (std::min)(radius, 120.0f);
        // Collection is centred on the player and cached while the camera can move around them.
        const float storefrontRadius = (std::min)(radius, Protocol::StorefrontRange + 20.0f);
        const float radiusSquared = radius * radius;
        const float nonBuildingRadiusSquared = nonBuildingRadius * nonBuildingRadius;
        const float decalRadiusSquared = decalRadius * decalRadius;
        const float storefrontRadiusSquared = storefrontRadius * storefrontRadius;
        const float buildingRadiusSquared = includeBuildings ? radiusSquared : storefrontRadiusSquared;
        struct VehicleBounds
        {
            uintptr_t entity;
            Placement placement;
            float minBox[3];
            float maxBox[3];
        };
        std::vector<VehicleBounds> vehicleBounds;
        uint32_t exteriorSkipped = 0;
        auto* buildingPool = CBuilding::GetBuildingPool();
        auto* animatedPool = SceneCEBase() ? CBuilding::AnimatedPool() : nullptr;
        enum class Collection { Dynamic, Static, MovingRoot };
        auto visit = [&](uintptr_t entity, uint32_t flags, Collection collection = Collection::Dynamic, int32_t animatedHandle = -1)
        {
            uint16_t index;
            if (!Copy(&index, entity + 0x2e, sizeof(index)) || index >= ModelCount)
                return;
            // The exterior shell can intersect an occupied room, even when
            // the shell is fully opaque. Keep the entire interior, including
            // limbo (room zero), animated props and doorways. Test before
            // ranking, distant skyline selection and parent LOD grouping.
            if (enclosed && collection == Collection::Static && animatedHandle < 0 &&
                (flags & Protocol::InstanceFlags::Building) && Read<uint32_t>(entity+0x48) == UINT32_MAX)
            {
                ++exteriorSkipped;
                return;
            }
            auto& model = models[index];
            if (!seenModels[index])
            {
                seenModels.set(index);
                model = {};
                model.info = EntityClass::ModelInfo(index);
                model.valid = model.info && Copy(model.box, model.info + 0x20, sizeof(model.box));
                // Ambient 747s are ordinary CBuildings whose entire root moves in flight.
                model.movingRoot = model.valid && Read<uint32_t>(model.info + 0x3c) == 0xE63C5DAFu;
                // CTimeModelInfo: vtable type returns 3 and GetTimeInfo returns this+0x60. CE 0x9DEB61 tests its
                // first word against 1 << the game hour (for example 0x01f0007f for city windows at night).
                const auto vtable = Read<uintptr_t>(model.info);
                const auto typeMethod = Read<uintptr_t>(vtable + 3 * sizeof(uintptr_t));
                const auto timeMethod = Read<uintptr_t>(vtable + 5 * sizeof(uintptr_t));
                if ((Read<uint32_t>(typeMethod) & 0x00ffffffu) == 0x00c303b0u &&
                    Read<uint32_t>(timeMethod) == 0xc360418du)
                    model.timed = Copy(&model.timeMask, model.info + 0x60, sizeof(model.timeMask));
                for (int axis = 0; model.valid && axis < 3; ++axis)
                    model.valid = std::isfinite(model.box[0][axis]) && std::isfinite(model.box[1][axis]) && model.box[0][axis] <= model.box[1][axis];
            }
            const bool movingRoot = collection == Collection::MovingRoot;
            if (movingRoot && !model.movingRoot) return;
            if (collection == Collection::Static && (flags & Protocol::InstanceFlags::Building) && animatedHandle < 0 && model.movingRoot)
            {
                // Remember even distant roots. A cached world-space copy in either the
                // static TLAS or the horizon would survive at an obsolete position.
                if (buildingPool) staticCache.movingRoots.push_back(buildingPool->GetIndex(reinterpret_cast<void*>(entity)));
                return;
            }
            Placement placement;
            if (model.timed && CClock::ms_nGameClockHours)
            {
                // The native test uses the forced hour when it is set (-1 means use the game clock).
                const auto clock = reinterpret_cast<uintptr_t>(CClock::ms_nGameClockHours);
                int32_t forcedHour = -1;
                Copy(&forcedHour, clock + 0x0c, sizeof(forcedHour));
                const int hour = forcedHour >= 0 && forcedHour < 24 ? forcedHour : CClock::GetHours();
                if (hour < 24 && !(model.timeMask & (1u << hour)))
                    return;
            }
            if (!model.valid || !GetPlacement(entity, placement))
                return;
            bool requiresPose = false;
            if (flags & Protocol::InstanceFlags::Ped)
            {
                // Occupants need live skinning. Only suppress the standing
                // fallback that would protrude through the roof.
                const float px = placement.rows[0][3], py = placement.rows[1][3], pz = placement.rows[2][3];
                for (const auto& vb : vehicleBounds)
                {
                    const float dx = px - vb.placement.rows[0][3];
                    const float dy = py - vb.placement.rows[1][3];
                    const float dz = pz - vb.placement.rows[2][3];
                    const float lx = vb.placement.rows[0][0] * dx + vb.placement.rows[1][0] * dy + vb.placement.rows[2][0] * dz;
                    const float ly = vb.placement.rows[0][1] * dx + vb.placement.rows[1][1] * dy + vb.placement.rows[2][1] * dz;
                    const float lz = vb.placement.rows[0][2] * dx + vb.placement.rows[1][2] * dy + vb.placement.rows[2][2] * dz;
                    if (lx > vb.minBox[0] + 0.05f && lx < vb.maxBox[0] - 0.05f &&
                        ly > vb.minBox[1] + 0.05f && ly < vb.maxBox[1] - 0.05f &&
                        lz > vb.minBox[2] && lz < vb.maxBox[2] + 0.15f)
                    {
                        requiresPose = true;
                        break;
                    }
                }
            }
            const auto bounds = WorldBounds(placement, model);
            const float distanceSquared = bounds.DistanceSquared(centre);
            float limitSquared = (flags & Protocol::InstanceFlags::Building) != 0
                ? buildingRadiusSquared : nonBuildingRadiusSquared;
            if (camera.independent && (flags & Protocol::InstanceFlags::Vehicle) && distanceSquared > limitSquared &&
                camera.frustum.count && bounds.Intersects(camera.frustum))
                limitSquared = vehicleRadius*vehicleRadius;
            if (camera.independent && (flags & Protocol::InstanceFlags::Ped) && entity != playerPed &&
                distanceSquared > nonBuildingRadiusSquared && !requiresPose && bounds.Intersects(camera.frustum))
                limitSquared = (std::min)(radiusSquared,240.f*240.f);
            const float farLimit = std::clamp(currentFrame.FarClip > 100.f ? currentFrame.FarClip : 2500.f, 500.f, 4500.f);
            if (independentView && movingRoot)
                limitSquared = farLimit * farLimit;
            else if (independentView && (flags & Protocol::InstanceFlags::Building) &&
                distanceSquared > 320.f * 320.f && distanceSquared <= farLimit * farLimit)
            {
                if (!SceneCEBase() || Read<uint8_t>(entity + 0x63) > 0)
                {
                    const float sx = bounds.max[0] - bounds.min[0];
                    const float sy = bounds.max[1] - bounds.min[1];
                    const float sz = bounds.max[2] - bounds.min[2];
                    if (sx * sx + sy * sy + sz * sz > 225.f && !Read<uintptr_t>(entity + 0x4c))
                        farCandidates.push_back({ placement, entity, 0, index, flags, distanceSquared, bounds, 0.f, 0, false, -1 });
                }
            }
            if (movingView && independentView && collection == Collection::Static && !movingRoot &&
                (flags & Protocol::InstanceFlags::Building) && distanceSquared > limitSquared &&
                distanceSquared < (radius+64.f)*(radius+64.f) && bounds.Intersects(camera.frustum))
            {
                const float future = bounds.DistanceSquared(predicted);
                if (future < limitSquared)
                    prefetch.push_back({placement,entity,0,index,flags,distanceSquared,bounds,future,0,false,animatedHandle});
            }
            if (distanceSquared <= limitSquared)
            {
                // Skip faded-out MLO interior LOD shells (e.g., SS_hospLOD) and hidden entities whose
                // native alpha at CEntity+0x63 is 0 so they never block open interior doorways.
                if (SceneCEBase() && (movingRoot || distanceSquared < 150.f * 150.f) &&
                    (flags & (Protocol::InstanceFlags::Building | Protocol::InstanceFlags::Object)) &&
                    Read<uint8_t>(entity + 0x63) == 0)
                    return;
                constexpr uint32_t propFlags = 0x40010000u;
                if (independentView && (flags & Protocol::InstanceFlags::Object) &&
                    (Read<uint32_t>(entity+0x24)&propFlags) == propFlags &&
                    ProceduralGround::ReplacedByGrass(entity,index,std::sqrt(distanceSquared))) return;
                const bool dynamic = (flags & (Protocol::InstanceFlags::Vehicle | Protocol::InstanceFlags::Ped)) != 0;
                const uintptr_t parent = dynamic ? 0 : Read<uintptr_t>(entity + 0x4c);
                uint32_t surface = 0;
                if (!dynamic && rules)
                    for (const auto& r:*rules)
                    {
                        if (r.model!=int(index) || !r.Active(hourNow) || !r.Contains(placement.rows[0][3],
                            placement.rows[1][3],placement.rows[2][3])) continue;
                        if (r.hide) return;
                        if (r.family) surface=(surface&~(7u<<Protocol::SurfaceFlags::FamilyShift)) |
                            (r.family<<Protocol::SurfaceFlags::FamilyShift);
                        if (r.dry) surface|=Protocol::SurfaceFlags::Dry;
                        if (r.removeBake) surface|=Protocol::SurfaceFlags::RemoveBake;
                    }
                auto& outCandidates = collection == Collection::Static ? staticCandidates : candidates;
                outCandidates.push_back({ placement, entity, parent, index, flags, distanceSquared, bounds, 0.f, surface, requiresPose, animatedHandle });
                if (flags & Protocol::InstanceFlags::Building)
                    ++stats.buildings;
                else if (flags & Protocol::InstanceFlags::Vehicle)
                {
                    ++stats.vehicles;
                    vehicleBounds.push_back({
                        entity, placement,
                        { model.box[0][0], model.box[0][1], model.box[0][2] },
                        { model.box[1][0], model.box[1][1], model.box[1][2] }
                    });
                }
                else if (flags & Protocol::InstanceFlags::Ped)
                    ++stats.peds;
                else
                    ++stats.objects;
            }
        };
        std::unordered_set<uintptr_t> activeDummyObjects;
        const bool objects = CObject::ForEachObject([&](uintptr_t entity)
        {
            if (const auto dummy = Read<uintptr_t>(entity + 0x27C); dummy > 0x10000)
                activeDummyObjects.insert(dummy);
            visit(entity, Protocol::InstanceFlags::Object);
        });
        const bool vehicles = CVehicle::ForEachVehicle([&](uintptr_t entity) { visit(entity, Protocol::InstanceFlags::Vehicle); });
        CPed::ForEachPed([&](uintptr_t entity) { visit(entity, Protocol::InstanceFlags::Ped); });
        if (camera.water) CollectWaterBlasts(now,centre);
        const auto reflections = ReflectedPriorityFrusta(camera);
        {
            std::lock_guard lock(priorityCameraMutex);
            priorityReflections = reflections;
        }
        const auto visibleInGlass = [&](const WorldBox& bounds)
        {
            return std::ranges::any_of(reflections, [&](const auto& frustum) { return bounds.Intersects(frustum); });
        };
        // Reject distant boxes against the union before testing up to 48 lights.
        WorldBox lightBounds{};
        if (!casters.empty())
        {
            for (int k = 0; k < 3; ++k)
            {
                lightBounds.min[k] = FLT_MAX;
                lightBounds.max[k] = -FLT_MAX;
            }
            for (const auto& region : casters)
            {
                const float radius = std::sqrt(region.radiusSquared) + 0.01f;
                for (int k = 0; k < 3; ++k)
                {
                    lightBounds.min[k] = (std::min)(lightBounds.min[k], region.center[k] - radius);
                    lightBounds.max[k] = (std::max)(lightBounds.max[k], region.center[k] + radius);
                }
            }
        }
        const auto affectsLighting = [&](const WorldBox& bounds) {
            if (casters.empty()) return false;
            for (int k = 0; k < 3; ++k)
                if (bounds.max[k] < lightBounds.min[k] || bounds.min[k] > lightBounds.max[k]) return false;
            return std::ranges::any_of(casters, [&](const auto& region) {
                return bounds.DistanceSquared(region.center) <= region.radiusSquared;
            });
        };
        const bool rankPoses = camera.adaptive && !(disabledQuality.load(std::memory_order_relaxed) &
            RenderScene::AccelerationOptions::WeightedPoses);
        nextPosePriority.clear();
        const float reflectedPedDistance = (std::min)(nonBuildingRadius, Protocol::StorefrontRange);
        for (auto& candidate : candidates)
        {
            candidate.priorityDistanceSquared = candidate.distanceSquared;
            if (candidate.distanceSquared > 20.f * 20.f && affectsLighting(candidate.bounds))
                candidate.priorityDistanceSquared = (std::max)(400.f, candidate.distanceSquared * 0.6f);
            // Preserve close, player and mirror priorities. When pose slots
            // run out, favour moving and visible actors over distant idle ones.
            if (rankPoses && (candidate.flags & (Protocol::InstanceFlags::Ped | Protocol::InstanceFlags::Vehicle)))
            {
                PosePriority state{};
                for (int k = 0; k < 3; ++k) state.position[k] = candidate.placement.rows[k][3];
                if (auto old = lastPosePriority.find(candidate.entity); old != lastPosePriority.end())
                {
                    float d2 = 0;
                    for (int k = 0; k < 3; ++k)
                    {
                        const float delta = state.position[k] - old->second.position[k];
                        d2 += delta*delta;
                    }
                    state.motion = (std::max)(0.8f * old->second.motion, (std::min)(1.f, d2 * 100.f));
                }
                nextPosePriority.emplace(candidate.entity,state);
                if (candidate.distanceSquared > 400.f)
                {
                    const bool visible = candidate.bounds.Intersects(camera.frustum);
                    const bool mirrored = visibleInGlass(candidate.bounds);
                    const float weight = (mirrored ? 0.50f : visible ? 0.72f : 1.f) * (1.f - 0.20f*state.motion);
                    candidate.priorityDistanceSquared = (std::max)(400.f, candidate.priorityDistanceSquared * weight);
                }
            }
            if ((candidate.flags & Protocol::InstanceFlags::Ped) == 0)
                continue;
            if (candidate.entity == playerPed)
                candidate.priorityDistanceSquared = -2.0f;
            else if (candidate.distanceSquared <= reflectedPedDistance * reflectedPedDistance && visibleInGlass(candidate.bounds))
                candidate.priorityDistanceSquared = -1.0f;
        }
        lastPosePriority.swap(nextPosePriority);
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
        {
            if (a.priorityDistanceSquared != b.priorityDistanceSquared)
                return a.priorityDistanceSquared < b.priorityDistanceSquared;
            return a.distanceSquared != b.distanceSquared ? a.distanceSquared < b.distanceSquared : a.entity < b.entity;
        });

        bool buildings = true;
        bool dummyObjects = true;
        std::unordered_map<uint32_t, std::vector<std::shared_ptr<const Mesh>>> byModel;
        auto hasWorldGeometry = [](const auto& meshes)
        {
            return std::ranges::any_of(meshes, [](const auto& mesh) { return !mesh->storefront && !mesh->emissiveOnly; });
        };
        auto resolveModelMeshes = [&](const Candidate& candidate) -> const std::vector<std::shared_ptr<const Mesh>>&
        {
            const auto modelIndex = candidate.model;
            const bool allowSkinned = (candidate.flags & Protocol::InstanceFlags::Vehicle) != 0;
            const bool object = (candidate.flags & Protocol::InstanceFlags::Object) != 0;
            const bool closeObject = object && candidate.distanceSquared <= 25.0f * 25.0f;
            auto selection = allowSkinned ? DrawableMeshes::World :
                closeObject ? DrawableMeshes::PedProp : DrawableMeshes::WorldAndStorefronts;
            if (!includeBuildings && (candidate.flags & Protocol::InstanceFlags::Building) != 0)
            {
                // Road and terrain sections share the building pool. Only inspect the solid meshes of broad, shallow
                // models near street level, then keep their shallow triangles for the reflection rays.
                const auto& bounds = candidate.bounds;
                const float width = (std::max)(bounds.max[0] - bounds.min[0], bounds.max[1] - bounds.min[1]);
                const float height = bounds.max[2] - bounds.min[2];
                const bool groundCandidate = width >= 4.0f && height <= (std::max)(2.0f, width / 3.0f) &&
                    bounds.min[2] <= centre[2] + 8.0f;
                selection = groundCandidate ? DrawableMeshes::GroundAndStorefronts : DrawableMeshes::Storefronts;
            }
            const bool animated = candidate.animatedHandle >= 0;
            const bool distantVehicle = allowSkinned && candidate.distanceSquared > nonBuildingRadiusSquared;
            const uint32_t key = (distantVehicle ? (1u << 23) : 0u) |
                uint32_t(modelIndex) | (uint32_t(selection) << 16) | (animated ? (1u << 22) : 0u) |
                (allowSkinned ? (1u << 20) : 0u) | ((candidate.flags & Protocol::InstanceFlags::Object) ? (1u << 21) : 0u);
            auto [entry, added] = byModel.try_emplace(key);
            if (added)
            {
                const auto drawable = ReadDrawable(modelIndex);
                if (!drawable)
                    ++stats.unloaded;
                entry->second = ReadMeshes(drawable, modelIndex, now, stats, allowSkinned, selection, false, nullptr, animated, distantVehicle, object);
                if (distantVehicle && !hasWorldGeometry(entry->second))
                    entry->second = ReadMeshes(drawable, modelIndex, now, stats, true, selection);
                // Breakable fragment props (CDummyObject/CObject) often have an empty root drawable at frag+0xB4
                // and store the undamaged component drawables at fragTypeChild +0x90.
                const bool missingRoot = selection == DrawableMeshes::Storefronts ? entry->second.empty() : !hasWorldGeometry(entry->second);
                const auto info = models[modelIndex].info;
                const bool traffic = selection == DrawableMeshes::WorldAndStorefronts && info &&
                    Read<uint8_t>(info + 0x43) == 3;
                const auto signalLens = [](const auto& mesh) { return mesh->IsSignal(); };
                // A pole in the root does not imply the separate head drawables are present.
                if (missingRoot || (traffic && !std::ranges::any_of(entry->second, signalLens)))
                {
                    if (info)
                    {
                        const auto frag = Read<uintptr_t>(info + 8);
                        if (frag > 0x10000)
                        {
                            const auto [children,childCount] = ReadFragmentChildren(frag);
                            if (childCount)
                            {
                                const bool bindChildren = traffic || (candidate.flags & Protocol::InstanceFlags::Object) != 0;
                                uintptr_t skeleton{};
                                const bool readable = !bindChildren || Copy(&skeleton, drawable + 0x0C, sizeof(skeleton));
                                for (uint32_t k = 0; k < childCount; ++k)
                                {
                                    const auto child = Read<uintptr_t>(children + size_t(k) * sizeof(uintptr_t));
                                    if (child <= 0x10000)
                                        continue;
                                    const auto childDrw = Read<uintptr_t>(child + 0x90);
                                    if (childDrw <= 0x10000)
                                        continue;
                                    std::array<float, 12> bindTransform{};
                                    // A failed binding must not put a bone-local mesh at the model origin.
                                    // Drawables without a skeleton keep their model-space coordinates.
                                    if (!readable || (skeleton && !FragmentBindTransform(skeleton, child, bindTransform)))
                                    {
                                        ++stats.meshes[size_t(MeshStatus::Invalid)];
                                        continue;
                                    }
                                    const bool haveBindTransform = skeleton != 0;
                                    auto part = ReadMeshes(childDrw, modelIndex, now, stats, allowSkinned, selection,
                                        haveBindTransform, haveBindTransform ? &bindTransform : nullptr);
                                    if (!missingRoot && (!haveBindTransform || !std::ranges::any_of(part, signalLens)))
                                        continue;
                                    for (auto& m : part)
                                        entry->second.push_back(std::move(m));
                                }
                            }
                        }
                    }
                }
            }
            return entry->second;
        };

        if (refreshStatic)
        {
            static const CpuScopes::Id staticId("DXR.Collect.Static");
            const CpuScopes::Scope staticScope(staticId);
            staticCache.movingRoots.clear();
            buildings = CBuilding::ForEachBuilding([&](uintptr_t entity) { visit(entity, Protocol::InstanceFlags::Building, Collection::Static); });
            // Include both HD and LOD entries before grouping parents. The
            // shell is often the entire building, even for one spinning sign.
            if (animatedPool)
                for (int32_t i = 0; i < animatedPool->m_nSize; ++i)
                    if (auto* slot = animatedPool->GetSlot(i))
                        visit(reinterpret_cast<uintptr_t>(slot), Protocol::InstanceFlags::Building,
                            Collection::Static, animatedPool->GetIndex(slot));
            const uint32_t objBeforeDummy = stats.objects;
            dummyObjects = CDummyObject::ForEachDummyObject([&](uintptr_t entity) { visit(entity, Protocol::InstanceFlags::Object, Collection::Static); });
            constexpr float nearDistanceSquared = 45.0f * 45.0f;
            constexpr uint64_t visibilityGraceMs = 2000;
            std::erase_if(staticCache.visibleUntil, [now](const auto& entry) { return entry.second <= now; });
            for (auto& candidate : staticCandidates)
            {
                candidate.priorityDistanceSquared = candidate.distanceSquared;
                if (candidate.distanceSquared <= nearDistanceSquared)
                    continue;
                const bool visible = candidate.bounds.Intersects(camera.frustum) || visibleInGlass(candidate.bounds) ||
                    affectsLighting(candidate.bounds);
                if (visible)
                    staticCache.visibleUntil[candidate.entity] = now + visibilityGraceMs;
                const float weight = visible ? 0.5f : staticCache.visibleUntil.contains(candidate.entity) ? 0.7f : 1.0f;
                const float ahead = movingView && visible ? candidate.bounds.DistanceSquared(predicted) : candidate.distanceSquared;
                candidate.priorityDistanceSquared = (std::max)(nearDistanceSquared,
                    (std::min)(candidate.distanceSquared,ahead)*weight);
            }
            // Small, distant dummy props only. Buildings, parent LOD groups, dynamic
            // casters and recently visible props stay eligible for secondary rays.
            if (camera.adaptive && camera.frustum.count)
                std::erase_if(staticCandidates, [&](const Candidate& c)
                {
                    if (c.parent || !(c.flags & Protocol::InstanceFlags::Object) || c.distanceSquared < 80.f * 80.f ||
                        staticCache.visibleUntil.contains(c.entity)) return false;
                    float diagonal = 0;
                    for (int k = 0; k < 3; ++k)
                    {
                        const float size = c.bounds.max[k] - c.bounds.min[k];
                        diagonal += size * size;
                    }
                    return diagonal < 1.f;
                });
            // Sort a compact key instead of moving a transform and bounds on every swap.
            struct Ranked { float priority, distance; const Candidate* candidate; };
            static std::vector<Ranked> ranked;
            ranked.clear();
            ranked.reserve(staticCandidates.size());
            for (const auto& c : staticCandidates)
            {
                float prio = c.priorityDistanceSquared;
                // Keep distant LOD/SLOD city skyline buildings ahead of behind-camera props when near MaxInstances.
                if (independentView && !c.parent && (c.flags & Protocol::InstanceFlags::Building) &&
                    c.distanceSquared > 220.f * 220.f)
                {
                    const float sx = c.bounds.max[0] - c.bounds.min[0];
                    const float sy = c.bounds.max[1] - c.bounds.min[1];
                    const float sz = c.bounds.max[2] - c.bounds.min[2];
                    if (sx * sx + sy * sy + sz * sz > 400.f)
                        prio *= 0.08f;
                }
                ranked.push_back({prio, c.distanceSquared, &c});
            }
            std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b)
            {
                if (a.priority != b.priority) return a.priority < b.priority;
                return a.distance != b.distance ? a.distance < b.distance : a.candidate->entity < b.candidate->entity;
            });
            struct BuildingLodGroup
            {
                const Candidate* parent = nullptr;
                bool keepDetail = false;
                bool useParent = false;
                bool protectedDetail = false;
                bool hasEmissionDetail = false;
                uint32_t transition = 0;
                uint8_t nativeAlpha = 0;
                float nearest = 1.e9f;
            };
            std::unordered_map<uintptr_t, BuildingLodGroup> lodGroups;
            for (const auto& item : ranked)
            {
                const auto& candidate = *item.candidate;
                if (candidate.parent)
                {
                    auto& g = lodGroups[candidate.parent];
                    g.keepDetail |= !(candidate.flags & Protocol::InstanceFlags::Building);
                    g.nearest = (std::min)(g.nearest, candidate.distanceSquared);
                    g.protectedDetail |= staticCache.visibleUntil.contains(candidate.entity);
                    const auto alpha = SceneCEBase() ? Read<uint8_t>(candidate.entity + 0x63) : uint8_t(255);
                    g.nativeAlpha = (std::max)(g.nativeAlpha, alpha);
                }
            }
            for (const auto& item : ranked)
            {
                const auto& candidate = *item.candidate;
                const auto group = lodGroups.find(candidate.entity);
                if (group == lodGroups.end())
                    continue;
                auto& g = group->second;
                if (candidate.flags & Protocol::InstanceFlags::Building)
                {
                    const float distance = std::sqrt((std::min)(candidate.distanceSquared,g.nearest));
                    // Preserve native fades, reflected geometry, casters and
                    // recently visible groups. Only shift the fallback LOD band.
                    const float pressure = camera.frustum.count && !g.protectedDetail &&
                        !staticCache.visibleUntil.contains(candidate.entity) ? camera.lodPressure : 0.f;
                    const float radiusHD = std::sqrt(DetailedBuildingRadiusSquared) - 16.f*pressure;
                    const bool native = g.nativeAlpha > 0 && g.nativeAlpha < 239;
                    const int detail = native ? g.nativeAlpha :
                        (g.nativeAlpha >= 239 && distance < 280.f) ? 255 :
                        int(255.f * std::clamp((radiusHD+18.f-distance)/36.f,0.f,1.f));
                    if (detail < 255)
                    {
                        g.parent = &candidate;
                        if (detail) g.transition = Protocol::SurfaceFlags::LodTransition |
                            (uint32_t(detail)<<16) | (((candidate.entity>>4)*2654435761u)&0xff000000u);
                    }
                }
                // A higher LOD may cover several groups. Only replace groups of leaf buildings.
                if (candidate.parent)
                    lodGroups.at(candidate.parent).keepDetail = true;
            }

            std::unordered_set<uintptr_t> staticLodParents;
            for (const auto& item : ranked)
            {
                const auto& candidate = *item.candidate;
                const auto group = lodGroups.find(candidate.parent);
                if (group != lodGroups.end() && group->second.parent && !group->second.keepDetail)
                {
                    if (!group->second.useParent)
                    {
                        const auto& parent = *group->second.parent;
                        const auto& meshes = resolveModelMeshes(parent);
                        group->second.useParent = std::ranges::any_of(meshes,
                            [](const auto& mesh) { return !mesh->decal && !mesh->storefront; });
                        group->second.keepDetail = !group->second.useParent;
                    }
                    if (group->second.useParent && !group->second.transition)
                        continue;
                }
                const auto& meshes = resolveModelMeshes(candidate);
                if (group == lodGroups.end()) continue;
                if (hasWorldGeometry(meshes))
                    staticLodParents.insert(candidate.parent);
                else if (std::ranges::any_of(meshes, [](const auto& mesh) { return mesh->emissiveOnly; }))
                    group->second.hasEmissionDetail = true;
                else if (group->second.useParent)
                    group->second.transition = 0; // keep the parent solid if a child failed to stream
            }
            staticCache.instances.clear();
            staticCache.movingParts.clear();
            staticCache.signTracks.clear();
            staticCache.storefronts.clear();
            staticCache.instances.reserve(staticCandidates.size() * 2);
            uint32_t omittedLod = 0;
            for (const auto& item : ranked)
            {
                const auto& candidate = *item.candidate;
                const auto group = lodGroups.find(candidate.parent);
                if (group != lodGroups.end() && group->second.useParent && !group->second.transition)
                {
                    ++stats.buildingsReplacedByLod;
                    continue;
                }
                const auto root = lodGroups.find(candidate.entity);
                const bool blending = root != lodGroups.end() && root->second.useParent && root->second.transition;
                if ((root==lodGroups.end() || !root->second.useParent) && staticLodParents.contains(candidate.entity))
                {
                    ++omittedLod;
                    continue;
                }
                // Separate window/sign drawables can consist entirely of emission.
                // Their LOD quads sit in front of the simplified facade. Retire
                // only that layer, preserving any solid parent geometry.
                const bool omitEmission = root != lodGroups.end() && !root->second.useParent && root->second.hasEmissionDetail;
                const bool isDummy = (candidate.flags & Protocol::InstanceFlags::Object) != 0;
                for (const auto& mesh : resolveModelMeshes(candidate))
                {
                    if (omitEmission && mesh->emissiveOnly) continue;
                    if ((mesh->decal && candidate.distanceSquared > decalRadiusSquared) ||
                        (mesh->storefront && candidate.distanceSquared > storefrontRadiusSquared))
                        continue;
                    auto& instances = mesh->storefront ? staticCache.storefronts : staticCache.instances;
                    if (instances.size() == Protocol::MaxInstances)
                        continue;
                    auto& instance = instances.emplace_back();
                    instance.modelIndex = candidate.model;
                    instance.mesh = mesh;
                    // Parent and children form one visibility transaction, including
                    // both halves of a native cross-fade.
                    if (!mesh->storefront && !mesh->buildingBone && (candidate.parent || root != lodGroups.end()))
                    {
                        const auto family = candidate.parent ? candidate.parent : candidate.entity;
                        instance.placementSet = staticCache.swaps.Placement(uint32_t(family));
                        instance.incomplete = stats.incompleteModels.test(candidate.model);
                    }
                    if (!mesh->storefront && !mesh->decal)
                    {
                        if (blending && (mesh->emissiveOnly || staticLodParents.contains(candidate.entity)))
                            instance.surfaceOverride = root->second.transition | Protocol::SurfaceFlags::LodParent;
                        else if (group != lodGroups.end() && group->second.useParent)
                            instance.surfaceOverride = group->second.transition;
                    }
                    instance.surfaceOverride |= candidate.surface;
                    if (!isDummy && mesh->emissive && mesh->signMaterial.Bound() && !mesh->IsSignal())
                        instance.signTrack = BindSignTrack(candidate.entity, candidate.model, mesh->signMaterial.shader);
                    instance.sourceEntity = isDummy ? candidate.entity : 0;
                    instance.flags = candidate.flags;
                    instance.colorRgb8 = 0;
                    instance.detailedTexture = candidate.distanceSquared <= DetailedTextureRadiusSquared;
                    instance.closeTexture = candidate.distanceSquared <= CloseTextureRadiusSquared;
                    std::memcpy(instance.objectToWorld, candidate.placement.rows, sizeof(instance.objectToWorld));
                    if (mesh->buildingBone && candidate.animatedHandle >= 0)
                    {
                        instance.owner = candidate.entity;
                        staticCache.movingParts.push_back({std::move(instance), candidate.animatedHandle});
                        instances.pop_back();
                    }
                }
            }
            if (enclosureChanged || (debugSceneLog && enclosed && now >= nextLog))
                FusionLog::Write("RayTracing","Interior","handle %u, %u exterior buildings skipped, %zu static instances retained\n",
                    enclosed,exteriorSkipped,staticCache.instances.size());
            staticCache.enclosedInterior = enclosed;
            staticCache.centre[0] = centre[0];
            staticCache.centre[1] = centre[1];
            staticCache.centre[2] = centre[2];
            staticCache.eye = camera.eye;
            staticCache.radius = radius;
            staticCache.lastRefresh = now;
            staticCache.buildings = stats.buildings;
            staticCache.dummyObjects = stats.objects - objBeforeDummy;
            staticCache.lodParents = omittedLod;
            staticCache.buildingsReplacedByLod = stats.buildingsReplacedByLod;
            staticCache.includeBuildings = includeBuildings;
            staticCache.valid = true;

            // Rebuild far-horizon SLOD skyline mesh (320 m .. 4.5 km) every 2.5 s or after > 60 m travel.
            if (independentView && (!farCandidates.empty() || !farHorizonData.indices.empty()))
            {
                const float fdx = centre[0] - farHorizonData.centre[0];
                const float fdy = centre[1] - farHorizonData.centre[1];
                const float fdz = centre[2] - farHorizonData.centre[2];
                if (enclosureChanged || swapsChanged || !farHorizonData.serial || now - farHorizonData.lastBuild >= 2500 ||
                    fdx * fdx + fdy * fdy + fdz * fdz > 60.0f * 60.0f)
                {
                    const auto sectorKey = [](const Candidate& c) {
                        const auto x = int32_t(std::floor(c.placement.rows[0][3]/128.f));
                        const auto y = int32_t(std::floor(c.placement.rows[1][3]/128.f));
                        return (uint64_t(uint32_t(x))<<32) | uint32_t(y);
                    };
                    for (auto& c : farCandidates)
                        c.priorityDistanceSquared = c.bounds.DistanceSquared(predicted) *
                            (c.bounds.Intersects(camera.frustum) ? 0.55f : 1.f);
                    std::sort(farCandidates.begin(), farCandidates.end(), [](const Candidate& a, const Candidate& b) {
                        return a.priorityDistanceSquared == b.priorityDistanceSquared ? a.entity < b.entity :
                            a.priorityDistanceSquared < b.priorityDistanceSquared;
                    });
                    decltype(horizonSectors) nextSectors;
                    std::vector<Protocol::FarVertex> fv;
                    std::vector<uint32_t> fi;
                    // Select by visibility and distance, then pack the selected
                    // geometry in stable sector order to preserve buffer offsets.
                    struct Selected
                    {
                        uint64_t key;
                        const Candidate* candidate;
                        std::shared_ptr<const Mesh> mesh;
                    };
                    std::vector<Selected> selected;
                    size_t vertices = 0, indices = 0;
                    for (const auto& fc : farCandidates)
                    {
                        if (vertices >= Protocol::MaxFarVertices - 128 || indices >= Protocol::MaxFarIndices - 384)
                            break;
                        for (const auto& mesh : resolveModelMeshes(fc))
                        {
                            if (!mesh || mesh->decal || mesh->storefront || mesh->positions.empty() || mesh->indices.empty())
                                continue;
                            if (vertices + mesh->positions.size() > Protocol::MaxFarVertices ||
                                indices + mesh->indices.size() > Protocol::MaxFarIndices)
                                continue;
                            selected.push_back({sectorKey(fc),&fc,mesh});
                            vertices += mesh->positions.size();
                            indices += mesh->indices.size();
                        }
                    }
                    std::stable_sort(selected.begin(),selected.end(),[](const Selected& a,const Selected& b) {
                        return a.key == b.key ? a.candidate->entity < b.candidate->entity : a.key < b.key;
                    });
                    fv.reserve(vertices);
                    fi.reserve(indices);
                    for (const auto& [key,candidate,mesh] : selected)
                    {
                        const auto& fc = *candidate;
                        const uint32_t baseV = static_cast<uint32_t>(fv.size());
                        auto& parts = nextSectors[key][fc.entity];
                        auto& part = parts.emplace_back();
                        const auto sector = horizonSectors.find(key);
                        if (sector != horizonSectors.end())
                        {
                            const auto prior = sector->second.find(fc.entity);
                            if (prior != sector->second.end() && parts.size() <= prior->second.size())
                            {
                                auto& prev = prior->second[parts.size()-1];
                                if (prev.meshId == mesh->id && prev.vertices.size() == mesh->positions.size() &&
                                    !std::memcmp(prev.rows,fc.placement.rows,sizeof(prev.rows)))
                                {
                                    part = std::move(prev);
                                    fv.insert(fv.end(),part.vertices.begin(),part.vertices.end());
                                    for (auto idx : mesh->indices) fi.push_back(baseV+idx);
                                    continue;
                                }
                            }
                        }
                        part.meshId = mesh->id;
                        std::memcpy(part.rows,fc.placement.rows,sizeof(part.rows));
                        const uint32_t tint = mesh->albedoRgb8 ? mesh->albedoRgb8 : 0x008A8E92u;
                        const auto& m = fc.placement.rows;
                        const bool hasN = mesh->normals.size() == mesh->positions.size();
                        for (size_t vi = 0; vi < mesh->positions.size(); ++vi)
                        {
                            const auto& lp = mesh->positions[vi];
                            Protocol::FarVertex v{};
                            v.X = lp[0] * m[0][0] + lp[1] * m[0][1] + lp[2] * m[0][2] + m[0][3];
                            v.Y = lp[0] * m[1][0] + lp[1] * m[1][1] + lp[2] * m[1][2] + m[1][3];
                            v.Z = lp[0] * m[2][0] + lp[1] * m[2][1] + lp[2] * m[2][2] + m[2][3];
                            v.ColorRgb8 = tint;
                            float nx = 0.0f, ny = 0.0f, nz = 1.0f;
                            if (hasN)
                            {
                                const uint32_t pn = mesh->normals[vi];
                                const float ox = float(int16_t(pn & 0xFFFFu)) * (1.0f / 32767.0f);
                                const float oy = float(int16_t(pn >> 16u)) * (1.0f / 32767.0f);
                                float oz = 1.0f - std::abs(ox) - std::abs(oy);
                                float lnx = ox, lny = oy;
                                if (oz < 0.0f)
                                {
                                    lnx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
                                    lny = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
                                }
                                nx = lnx * m[0][0] + lny * m[0][1] + oz * m[0][2];
                                ny = lnx * m[1][0] + lny * m[1][1] + oz * m[1][2];
                                nz = lnx * m[2][0] + lny * m[2][1] + oz * m[2][2];
                                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                                if (len > 1e-4f) { nx /= len; ny /= len; nz /= len; }
                            }
                            v.PackedNormal = PackFarNormal10(nx, ny, nz);
                            fv.push_back(v);
                        }
                        part.vertices.assign(fv.begin()+baseV,fv.end());
                        for (uint32_t idx : mesh->indices)
                            fi.push_back(baseV + idx);
                    }
                    horizonSectors.swap(nextSectors);
                    std::lock_guard lock(farHorizonMutex);
                    if (fi != farHorizonData.indices || fv.size() != farHorizonData.vertices.size() ||
                        (!fv.empty() && std::memcmp(fv.data(),farHorizonData.vertices.data(),fv.size()*sizeof(fv[0]))))
                    {
                        farHorizonData.vertices = std::move(fv);
                        farHorizonData.indices = std::move(fi);
                        ++farHorizonData.serial;
                    }
                    farHorizonData.centre[0] = centre[0];
                    farHorizonData.centre[1] = centre[1];
                    farHorizonData.centre[2] = centre[2];
                    farHorizonData.lastBuild = now;
                }
            }
        }
        else
        {
            stats.buildings = staticCache.buildings;
            stats.objects += staticCache.dummyObjects;
            stats.lodParents = staticCache.lodParents;
            stats.buildingsReplacedByLod = staticCache.buildingsReplacedByLod;
        }

        // Submit each root once in the dynamic prefix. The owner identifies its
        // previous transform, while all placements still share the model's BLAS.
        if (buildingPool)
        {
            for (const int32_t handle : staticCache.movingRoots)
            {
                if (handle < 0 || (handle >> 8) >= buildingPool->m_nSize) continue;
                if (auto* slot = buildingPool->GetAt(handle))
                    visit(reinterpret_cast<uintptr_t>(slot), Protocol::InstanceFlags::Building, Collection::MovingRoot);
            }
        }

        auto snapshot = std::make_shared<Snapshot>();
        snapshot->enclosedInterior = enclosed;
        snapshot->enclosedRoom = enclosedRoom;
        snapshot->swapRevision = staticCache.swaps.revision;
        snapshot->hidePlayerHead = FirstPersonHidesHead();
        const auto driverCar = FirstPersonInVehicle() && playerPed ? SeatedVehicle(playerPed) : 0;
        snapshot->sceneEpoch = sceneEpoch;
        snapshot->signUV.resize(staticCache.signTracks.size());
        for (size_t j = 0; j < staticCache.signTracks.size(); ++j)
            if (!SampleSignTrack(staticCache.signTracks[j], snapshot->signUV[j]))
                snapshot->signUV[j] = {};
        snapshot->includeBuildings = includeBuildings;
        const bool readDimmers = SceneCEBase() != 0;
        if (readDimmers) snapshot->dimmers.reserve(stats.vehicles);
        snapshot->instances.reserve((std::min)(candidates.size() * 4 + staticCache.storefronts.size(),
            size_t(Protocol::MaxInstances)));
        std::vector<Instance> storefronts;
        std::unordered_map<uintptr_t, std::vector<PedMesh>> byPed;
        std::optional<std::vector<PedMesh>> distantPed;
        std::unordered_set<uintptr_t> lodParents;
        for (const auto& candidate : candidates)
        {
            if (candidate.flags & Protocol::InstanceFlags::Ped)
            {
                auto& parts = byPed[candidate.entity];
                if (candidate.distanceSquared <= nonBuildingRadiusSquared)
                    parts = ReadPedMeshes(candidate.entity,candidate.entity == playerPed,
                        candidate.model,models[candidate.model].info,now,stats);
                if (parts.empty() && camera.independent && candidate.distanceSquared > 60.f*60.f &&
                    !candidate.requiresPose && candidate.entity != playerPed && !SeatedVehicle(candidate.entity))
                {
                    if (!distantPed) distantPed = ReadDistantPed(now,stats);
                    parts = *distantPed;
                }
                continue;
            }
            const auto& meshes = resolveModelMeshes(candidate);
            if (candidate.parent && hasWorldGeometry(meshes))
                lodParents.insert(candidate.parent);
        }
        uint32_t animatedPeds = 0;
        unsigned vehicleBudget = 4, contactBudget = 48, objectBudget = 16, movingCars = 0;
        std::erase_if(vehicleStates, [now](const auto& entry) { return now - entry.second.sampled > 3000; });
        // Leave packet space for new static meshes.
        WheelModels wheelModels;
        VehiclePaint vehiclePaint;
        constexpr size_t poseCapacity = Protocol::GeometryCapacity * 3 / 4;
        size_t poseBudget = poseCapacity;
        std::vector<SkinMatrix> skinMats;
        for (const auto& candidate : candidates)
        {
            if (lodParents.contains(candidate.entity))
            {
                ++stats.lodParents;
                continue;
            }
            const bool isPed = (candidate.flags & Protocol::InstanceFlags::Ped) != 0;
            const bool isCar = (candidate.flags & Protocol::InstanceFlags::Vehicle) != 0;
            const auto body = isCar ? ReadVehicleState(candidate, models[candidate.model], now, vehicleBudget) : VehicleState{};
            const auto& rows = candidate.placement.rows;
            const float xyz[] = {rows[0][3], rows[1][3], rows[2][3]};
            uint32_t contact = 0;
            float waterZ = 0;
            const bool object = (candidate.flags & Protocol::InstanceFlags::Object) != 0;
            auto& probesLeft = object ? objectBudget : contactBudget;
            if (camera.water && probesLeft && (isCar || isPed || object) &&
                candidate.distanceSquared < (object ? 38*38 : 96*96))
            {
                --probesLeft;
                float z = 0;
                if (Natives::GetWaterHeightNoWaves(xyz[0],xyz[1],xyz[2],&z) && std::isfinite(z))
                {
                    const float h = xyz[2] - z;
                    if (h >= -1.5f && h <= (body.heli ? 22.f : 4.f))
                    {
                        waterZ = z;
                        const float threshold = body.boat ? 2.2f : object ? 0.5f : 1.05f;
                        namespace W = Protocol::WaterContact;
                        contact = body.heli ? W::Downwash : h > threshold ? W::Airborne : body.boat ? W::Hull :
                            object ? W::Solid : isCar ? W::Submerged : W::Wade;
                        if (contact == W::Hull)
                        {
                            const auto& box = models[candidate.model].box;
                            const float halfWidth = (box[1][0]-box[0][0])*0.5f;
                            const float aft = -box[0][1], bow = box[1][1];
                            if (halfWidth > 0.1f && halfWidth < 10.f && aft > 0.f && aft < 25.f && bow > 0.f && bow < 25.f)
                                contact = W::HullShape(uint32_t((std::min)(255.f,halfWidth*100.f+0.5f)),
                                    uint32_t(aft*10.f+0.5f),uint32_t(bow*10.f+0.5f));
                        }
                        if (isPed && contact != W::Airborne)
                            if (auto* pool = CPed::GetPedPool(); pool && Natives::IsCharSwimming(pool->GetIndex(reinterpret_cast<void*>(candidate.entity))))
                                contact = W::Swim;
                    }
                }
            }
            const auto groupStart = snapshot->instances.size();
            const auto markGroup = [&](bool incomplete)
            {
                auto* pool = isCar ? CVehicle::GetCheckedVehiclePool() : CPed::GetPedPool();
                const auto handle = pool ? uint32_t(pool->GetIndex(reinterpret_cast<void*>(candidate.entity))) : uint32_t(candidate.entity);
                const auto kind = isCar ? Protocol::InstanceFlags::Vehicle : Protocol::InstanceFlags::Ped;
                const uint64_t key = (uint64_t(kind)<<48) | (uint64_t(candidate.model)<<32) | handle;
                if (groupStart == snapshot->instances.size() && !candidate.requiresPose &&
                    (isCar || !SeatedVehicle(candidate.entity)))
                    snapshot->missingOwners.push_back({key,{xyz[0],xyz[1],xyz[2]}});
                for (auto k=groupStart; k<snapshot->instances.size(); ++k)
                {
                    auto& part = snapshot->instances[k];
                    part.placementSet = key;
                    part.incomplete = incomplete || stats.incompleteModels.test(candidate.model) ||
                        snapshot->instances.size() == Protocol::MaxInstances;
                }
            };
            if (isCar)
                ReadVehicleShader(candidate.entity, candidate.model, *snapshot, readDimmers, vehiclePaint);
            if (isPed)
            {
                const auto& pedMeshes = byPed.at(candidate.entity);
                const float pedPos[3] = {
                    candidate.placement.rows[0][3],
                    candidate.placement.rows[1][3],
                    candidate.placement.rows[2][3]
                };
                PedPose pedPose{};
                bool skinThisPed = false;
                if (std::ranges::any_of(pedMeshes, [](const PedMesh& part) { return !part.mesh->skin.empty(); }))
                {
                    if (ReadSkinMatrices(candidate.entity, pedPos, skinMats, nullptr, &pedPose))
                    {
                        // Admit a whole actor at its actual palette size. The
                        // distance schedule throttles uploads for distant actors.
                        const auto parts = std::ranges::count_if(pedMeshes, [&](const PedMesh& pm) {
                            return pm.mesh->FitsSkeleton(skinMats.size());
                        });
                        const size_t recordBytes = sizeof(Protocol::Geometry) + skinMats.size() * sizeof(SkinMatrix);
                        if (!parts) ++stats.invalidPoses;
                        else if (!SceneSkin::ReservePose(poseBudget, size_t(parts), recordBytes)) ++stats.poseDeferred;
                        else
                        {
                            skinThisPed = true;
                            ++animatedPeds;
                        }
                    }
                    else ++stats.invalidPoses;
                }
                Placement posed{{{1.f, 0.f, 0.f, pedPos[0]}, {0.f, 1.f, 0.f, pedPos[1]}, {0.f, 0.f, 1.f, pedPos[2]}}};
                const auto car = skinThisPed ? SeatedVehicle(candidate.entity) : 0;
                if (car)
                {
                    const auto host = std::ranges::find(vehicleBounds, car, &VehicleBounds::entity);
                    VehiclePose pose{};
                    if (host != vehicleBounds.end() && ReadVehiclePose(car, pose))
                        AttachOccupant(posed, host->placement, pose);
                }
                const auto bones = skinThisPed ? std::make_shared<std::vector<SkinMatrix>>(std::move(skinMats)) : nullptr;
                for (const auto& pm : pedMeshes)
                {
                    const bool skinnedInstance = bones && pm.mesh->FitsSkeleton(bones->size());
                    if ((candidate.requiresPose || car) && !skinnedInstance) continue;
                    if (snapshot->instances.size() == Protocol::MaxInstances)
                        break;
                    auto& instance = snapshot->instances.emplace_back();
                    instance.owner = candidate.entity;
                    instance.modelIndex = candidate.model;
                    instance.mesh = pm.mesh;
                    instance.playerHead = pm.playerHead;
                    instance.contact = contact;
                    instance.waterZ = waterZ;
                    instance.overrideTexture = pm.diffuseTexture;
                    instance.flags = candidate.flags;
                    instance.colorRgb8 = 0;
                    instance.detailedTexture = true;
                    instance.closeTexture = candidate.distanceSquared <= CloseTextureRadiusSquared;
                    if (skinnedInstance)
                    {
                        const DynamicMeshKey key{ candidate.entity, pm.mesh->id };
                        auto [it, inserted] = pedDynamicIds.try_emplace(key, DynamicMeshEntry{ 0, now });
                        if (inserted)
                            it->second.id = ++nextMeshId;
                        it->second.lastUsed = now;
                        instance.dynamicMeshId = it->second.id;
                        instance.palette = bones;
                    }
                    const auto& transform = skinnedInstance ? posed : candidate.placement;
                    std::memcpy(instance.objectToWorld, transform.rows, sizeof(instance.objectToWorld));
                    stats.triangles += pm.mesh->indices.size() / 3;
                }
                if (skinThisPed)
                    AddPedProps(candidate, models[candidate.model].info, pedPose, posed, *snapshot, stats, now, contact, waterZ);
                markGroup(!skinThisPed && std::ranges::any_of(pedMeshes, [](const auto& pm) { return !pm.mesh->skin.empty(); }));
                continue;
            }
            BoneMask movingParts;
            std::shared_ptr<const std::vector<SkinMatrix>> carBones;
            if (isCar && candidate.distanceSquared < 35*35 && movingCars < 8 &&
                std::ranges::any_of(resolveModelMeshes(candidate), [](const auto& m) { return !m->skin.empty(); }) &&
                ReadSkinMatrices(candidate.entity, xyz, skinMats, &movingParts, nullptr, models[candidate.model].info))
            {
                ++movingCars;
                if (movingParts.any())
                    carBones = std::make_shared<std::vector<SkinMatrix>>(std::move(skinMats));
            }
            const auto& modelMeshes = resolveModelMeshes(candidate);
            for (const auto& mesh : modelMeshes)
            {
                if ((mesh->decal && candidate.distanceSquared > decalRadiusSquared) ||
                    (mesh->storefront && candidate.distanceSquared > storefrontRadiusSquared))
                    continue;
                auto& instances = mesh->storefront ? storefronts : snapshot->instances;
                if (instances.size() == Protocol::MaxInstances)
                    continue;
                auto& instance = instances.emplace_back();
                instance.modelIndex = candidate.model;
                instance.mesh = mesh;
                instance.flags = candidate.flags;
                instance.owner = candidate.entity;
                instance.surfaceOverride = candidate.surface;
                instance.colorRgb8 = isCar ? vehiclePaint.Resolve(*mesh) : 0u;
                // The outer lens and the controlled bulbs share a diffuse
                // atlas. Ordinary windshields use the same glass effect.
                if (isCar && (mesh->materialFlags & Protocol::InstanceFlags::ThinGlass) && mesh->grcTexture)
                    instance.lensGlass = std::ranges::any_of(modelMeshes, [&](const auto& other) {
                        return (other->materialFlags & Protocol::InstanceFlags::VehicleLamp) &&
                            other->grcTexture == mesh->grcTexture;
                    });
                instance.contact = contact;
                instance.waterZ = waterZ;
                if (isCar && !(mesh->materialFlags & Protocol::InstanceFlags::VehicleLamp))
                    instance.flags |= body.dirt << 24;
                const bool articulated = carBones && (mesh->influences & movingParts).any() && mesh->FitsSkeleton(carBones->size());
                const bool dented = !articulated && body.damage && (mesh->materialFlags & Protocol::InstanceFlags::CarPaint);
                if (articulated || dented)
                {
                    const auto& palette = articulated ? carBones : body.damage;
                    const size_t cost = palette->size() * sizeof(SkinMatrix) + sizeof(Protocol::Geometry);
                    if (cost <= poseBudget)
                    {
                        poseBudget -= cost;
                        const DynamicMeshKey key{ candidate.entity, mesh->id | (uint64_t(dented) << 63) };
                        auto [it, inserted] = pedDynamicIds.try_emplace(key, DynamicMeshEntry{0,now});
                        if (inserted) it->second.id = ++nextMeshId;
                        it->second.lastUsed = now;
                        instance.dynamicMeshId = it->second.id;
                        instance.palette = palette;
                        instance.deform = dented;
                    }
                }
                instance.detailedTexture = candidate.distanceSquared <= DetailedTextureRadiusSquared;
                instance.closeTexture = candidate.distanceSquared <= CloseTextureRadiusSquared;
                std::memcpy(instance.objectToWorld, candidate.placement.rows, sizeof(instance.objectToWorld));
                stats.triangles += mesh->indices.size() / 3;
            }
            if ((candidate.flags & Protocol::InstanceFlags::Vehicle) != 0)
            {
                if (independentView) CollectVehicleLamps(candidate,models[candidate.model].info,modelMeshes,*snapshot);
                AddMirrors(candidate,models[candidate.model].info,modelMeshes,carBones.get(),
                    driverCar == candidate.entity,*snapshot,stats);
                AddVehicleWheels(body.flats, vehiclePaint, candidate.entity, candidate.model, models[candidate.model].info,
                    candidate.placement, *snapshot, stats, now, candidate.distanceSquared, wheelModels);
                markGroup(!hasWorldGeometry(modelMeshes));
            }
        }
        if (independentView)
        {
            static RenderScene::WaterSampler farWater, nearWater;
            auto sample = [&](float x, float y, float& z)
            {
                return Natives::GetWaterHeightNoWaves(x,y,centre[2]+10.f,&z);
            };
            farWater.Update(centre,snapshot->water,now,4.f,64,sample);
            nearWater.Update(centre,snapshot->nearWater,now,1.f,64,sample);
        }
        // Warm streamed CPU meshes after the visible scene has had first
        // claim on the copy budget. Never request game streaming or force LODs.
        if (!prefetch.empty())
        {
            const size_t count = (std::min)(size_t(24),prefetch.size());
            std::partial_sort(prefetch.begin(),prefetch.begin()+count,prefetch.end(),
                [](const Candidate& a, const Candidate& b){ return a.priorityDistanceSquared < b.priorityDistanceSquared; });
            const auto start = stats.copied.total;
            for (size_t j=0; j<count && stats.copied.total-start < (256u<<10); ++j)
                resolveModelMeshes(prefetch[j]);
        }
        // Keep only moving parts in the dynamic prefix. Consecutive materials
        // of a rigid submodel share one pose and reuse their existing BLAS.
        int32_t lastHandle = -1;
        uint8_t lastBone = 0;
        bool validPart = false;
        Placement partPlacement{};
        for (const auto& part : staticCache.movingParts)
        {
            if (snapshot->instances.size() + storefronts.size() >= Protocol::MaxInstances) break;
            if (lastHandle != part.handle || lastBone != part.instance.mesh->buildingBone)
            {
                lastHandle = part.handle;
                lastBone = part.instance.mesh->buildingBone;
                validPart = BuildingPartPlacement(part, animatedPool, partPlacement);
            }
            if (!validPart) continue;
            auto& target = part.instance.mesh->storefront ? storefronts : snapshot->instances;
            auto& inst = target.emplace_back(part.instance);
            std::memcpy(inst.objectToWorld, partPlacement.rows, sizeof(inst.objectToWorld));
        }
        auto appendInstances = [&](const std::vector<Instance>& instances, bool skipReplacedDummies)
        {
            if (!skipReplacedDummies || activeDummyObjects.empty())
            {
                const size_t available = Protocol::MaxInstances - snapshot->instances.size();
                const size_t count = (std::min)(available, instances.size());
                snapshot->instances.insert(snapshot->instances.end(), instances.begin(), instances.begin() + count);
                return;
            }
            for (const auto& inst : instances)
            {
                if (snapshot->instances.size() == Protocol::MaxInstances)
                    break;
                if (inst.sourceEntity != 0 && activeDummyObjects.contains(inst.sourceEntity))
                    continue;
                snapshot->instances.push_back(inst);
            }
        };
        const auto worldInstanceCount = snapshot->instances.size();
        appendInstances(storefronts, false);
        appendInstances(staticCache.storefronts, true);

        // The large, static tail is immutable while a render-thread snapshot references it.
        if (refreshStatic || !staticCache.filtered || staticCache.replacements != activeDummyObjects)
        {
            auto filtered = std::make_shared<std::vector<Instance>>();
            filtered->reserve(staticCache.instances.size());
            for (const auto& inst : staticCache.instances)
                if (!inst.sourceEntity || !activeDummyObjects.contains(inst.sourceEntity))
                    filtered->push_back(inst);
            staticCache.replacements = std::move(activeDummyObjects);
            if (!staticCache.filtered || *filtered != *staticCache.filtered)
            {
                auto windows = std::make_shared<WindowList>();
                for (const auto& inst : *filtered)
                    CollectWindows(inst, *windows);
                staticCache.windows = std::move(windows);
                staticCache.filtered = std::move(filtered);
            }
        }
        snapshot->poseBytes = poseCapacity - poseBudget;
        auto split = snapshot->instances.begin() + worldInstanceCount;
        // Submit body parts and their rigid attachments together, before
        // storefronts can exhaust the new-mesh batch during streaming.
        auto firstWorld = std::stable_partition(snapshot->instances.begin(), split, [](const Instance& inst) {
            return (inst.flags & Protocol::InstanceFlags::Ped) || inst.dynamicMeshId != 0;
        });
        std::rotate(firstWorld, split, snapshot->instances.end());
        snapshot->world = staticCache.filtered;
        snapshot->windows = staticCache.windows;
        snapshot->worldCount = (std::min)(snapshot->world->size(), Protocol::MaxInstances - snapshot->instances.size());

        if (debugSceneLog && now >= nextLog)
        {
            nextLog = now + 3000;
            FusionLog::Write("RayTracing", "Scene", "peds animated %u of %u, attachment meshes %u, missing pose %u, pose budget deferred %u, mesh budget deferred %u, all palettes %zu/%zu bytes\n",
                animatedPeds, stats.peds, stats.attachmentCount, stats.invalidPoses, stats.poseDeferred, stats.pedMeshDeferred,
                snapshot->poseBytes, poseCapacity);
            size_t glassInstances = 0, emissiveInstances = 0, signalInstances = 0, additiveInstances = 0;
            for (size_t i = 0; i < snapshot->Size(); ++i)
            {
                glassInstances += snapshot->At(i).mesh->storefront;
                emissiveInstances += snapshot->At(i).mesh->emissive;
                signalInstances += snapshot->At(i).mesh->IsSignal();
                additiveInstances += snapshot->At(i).mesh->additiveBlend != 0;
            }
            FusionLog::Write("RayTracing", "Scene", "radius %.0f m at (%.1f, %.1f, %.1f), building geometry %s, pools %d/%d/%d/%d, animated pool %d moving meshes %zu, buildings %u, objects %u, vehicles %u, peds %u, unloaded models %u, LOD parents omitted %u, buildings replaced by LOD %u, instances %zu (%zu storefronts, %zu emissive including %zu traffic signals and %zu additive), triangles %zu, read %.2f MiB, cached %.2f MiB, textures %zu (%.2f MiB); meshes ready/shader/layout/buffers/budget/invalid %u/%u/%u/%u/%u/%u\n",
                radius, centre[0], centre[1], centre[2], includeBuildings ? "on" : "off", buildings, objects, dummyObjects, vehicles,
                animatedPool != nullptr, staticCache.movingParts.size(), stats.buildings, stats.objects, stats.vehicles, stats.peds,
                stats.unloaded, stats.lodParents, stats.buildingsReplacedByLod, snapshot->Size(), glassInstances, emissiveInstances, signalInstances, additiveInstances, stats.triangles,
                stats.copied.total / 1048576.0, cacheUsage.total / 1048576.0,
                reportedTextureCount.load(std::memory_order_relaxed), reportedTextureBytes.load(std::memory_order_relaxed) / 1048576.0,
                stats.meshes[0], stats.meshes[1], stats.meshes[2], stats.meshes[3], stats.meshes[4], stats.meshes[5]);
        }
        const auto previous = published.load();
        const bool geometryChanged = !previous || previous->sceneEpoch != snapshot->sceneEpoch ||
            previous->includeBuildings != snapshot->includeBuildings || previous->enclosedInterior != enclosed ||
            previous->enclosedRoom != enclosedRoom || previous->swapRevision != snapshot->swapRevision ||
            previous->world != snapshot->world ||
            previous->worldCount != snapshot->worldCount || previous->missingOwners != snapshot->missingOwners ||
            previous->instances != snapshot->instances;
        if (geometryChanged || previous->hidePlayerHead != snapshot->hidePlayerHead ||
            previous->dimmers != snapshot->dimmers || previous->signUV != snapshot->signUV)
        {
            // Visibility is checked against the submitted view in Publish.
            // Retain the geometry revision across changes to frame state.
            static uint64_t nextGeometrySerial = 0;
            snapshot->geometrySerial = geometryChanged ? ++nextGeometrySerial : previous->geometrySerial;
            published.store(std::move(snapshot));
        }
    }

    void ObserveSign(IDirect3DDevice9* real, UINT primitives, uint32_t frame, bool knownShader, uint32_t blend)
    {
        IDirect3DBaseTexture9* texture = nullptr;
        if (FAILED(real->GetTexture(0, &texture)) || !texture) return;
        const auto address = reinterpret_cast<uintptr_t>(texture);
        texture->Release();

        float strength[4]{};
        if (knownShader && (FAILED(real->GetPixelShaderConstantF(66, strength, 1)) ||
            !std::isfinite(strength[0]) || strength[0] < 0.f || strength[0] > 255.f)) return;
        if (blend && primitives && primitives <= 65535 && (!knownShader || strength[0] > 0.f))
        {
            uint16_t model{};
            const float* place = nullptr;
            if (EntityClass::CurrentModel(model, place))
            {
                std::lock_guard lock(additiveMutex);
                auto& observation = observedAdditive[AdditiveKey(model, primitives, address)];
                const auto now = GetTickCount64();
                if (blend != ObservedAlpha || !observation.blend || observation.blend == ObservedAlpha || now - observation.seen > 250)
                    observation = {blend, now};
            }
        }
        // Other effects can use unrelated constants. Retain their mesh UVs and material gain.
        if (!knownShader) return;
        // GTA computes UV as dot(globalAnimUV0/1.xyz, float3(uv, 1)).
        // The unused fourth components can contain NaNs even on valid draws.
        float world[4], uv[2][4];
        if (FAILED(real->GetVertexShaderConstantF(3, world, 1)) ||
            FAILED(real->GetVertexShaderConstantF(208, uv[0], 2))) return;
        for (int j = 0; j < 3; ++j)
            if (!std::isfinite(world[j]) || !std::isfinite(uv[0][j]) || !std::isfinite(uv[1][j]) ||
                std::abs(uv[0][j]) > 65536.f || std::abs(uv[1][j]) > 65536.f) return;

        const auto key = MakeSignKey(address, primitives, world[0], world[1], world[2]);
        const Protocol::EmissiveDraw draw{{uv[0][0], uv[0][1], uv[0][2]}, strength[0],
            {uv[1][0], uv[1][1], uv[1][2]}, 1.f};
        auto& sample = link.signSamples[key];
        const bool different = std::memcmp(&sample.draw, &draw, sizeof(draw)) != 0;
        if (sample.frame != frame)
        {
            // A reappearing texture can be a new frame of a cycling sampler.
            if (sample.frame && (different || frame - sample.frame > 1u)) sample.changed = frame;
            sample.draw = draw;
            sample.frame = frame;
            sample.ambiguous = false;
        }
        else if (different)
            sample.ambiguous = true;
    }

    // Animated map materials keep advancing outside the camera. Read the
    // parameter slots again, since the game can change their backing storage.
    bool LiveSignMaterial(const SignMaterial& m, uintptr_t sampler)
    {
        return m.Bound() && sampler >= m.params && (sampler - m.params) / sizeof(uintptr_t) < 32 &&
            Read<uintptr_t>(m.shader + 0x14) == m.params;
    }

    bool ReadSignDraw(const SignBinding& sign, Protocol::EmissiveDraw& out)
    {
        const auto& m = sign.material;
        if (!LiveSignMaterial(m, sign.parameter)) return false;
        if (sign.display)
        {
            if (DisplayHeader(sign.parameter).d3d!=sign.key.texture) return false;
        }
        else
        {
            const auto texture = ResolveGrcTexture(Read<uintptr_t>(sign.parameter));
            if (!texture || Read<uintptr_t>(texture + 0x18) != sign.key.texture) return false;
        }
        auto value = [&](uint8_t slot) { return Read<uintptr_t>(m.params + slot * sizeof(uintptr_t)); };
        Protocol::EmissiveDraw draw{};
        if (!Copy(draw.U, value(m.u), sizeof(draw.U)) || !Copy(draw.V, value(m.v), sizeof(draw.V)) ||
            !Copy(&draw.Strength, value(m.gain), sizeof(draw.Strength)) ||
            !(draw.Strength >= 0.f && draw.Strength <= 255.f)) return false;
        for (int i = 0; i < 3; ++i)
            if (!(std::abs(draw.U[i]) <= 65536.f && std::abs(draw.V[i]) <= 65536.f)) return false;
        draw.Active = 1.f;
        out = draw;
        return true;
    }

    // Follow a sampler swap on a bound material even before its next camera draw.
    uintptr_t SignTexture(SignKey key, uintptr_t parameter, const SignMaterial& material)
    {
        if (!parameter) return 0;
        const auto texture = ResolveGrcTexture(Read<uintptr_t>(parameter));
        if (!texture) return 0;
        const auto d3d = Read<uintptr_t>(texture + 0x18);
        if (!d3d || d3d == key.texture) return 0;
        if (LiveSignMaterial(material, parameter)) return texture;
        key.texture = d3d;
        const auto it = link.signSamples.find(key);
        return it != link.signSamples.end() && !it->second.ambiguous &&
            FrameHistory::Frame() - it->second.frame <= 1u ? texture : 0;
    }

    // Keep panel texture handles in sync with the current upload, including
    // motion-only frames. These emitters do not consume native light slots.
    unsigned PublishWindows(Protocol::FrameData& frame, const Snapshot* snapshot, PublishedPanes& publishedPanes)
    {
        if (!snapshot || !snapshot->windows || link.windowSlots.empty()) return 0;
        const Vector eye{frame.EyePosition[0], frame.EyePosition[1], frame.EyePosition[2]};
        float distance[Protocol::MaxWindows]{};
        unsigned count = 0;
        for (const auto& pane : *snapshot->windows)
        {
            if (pane.shadowOnly) continue;
            const float gain = pane.strength * (pane.night ? frame.NightEmission : 1.f);
            const auto delta = pane.center - eye;
            const float d2 = Dot(delta, delta);
            if (!(gain > 0.01f && d2 < 40.f*40.f)) continue;
            const auto slot = link.windowSlots.find(pane.meshId);
            if (slot == link.windowSlots.end()) continue;
            unsigned index = count;
            if (count == Protocol::MaxWindows)
            {
                index = unsigned(std::max_element(distance, distance + count) - distance);
                if (d2 >= distance[index]) continue;
            }
            else ++count;
            distance[index] = d2;
            publishedPanes[index] = &pane;
            frame.Windows[index] = { {pane.center.x, pane.center.y, pane.center.z}, pane.halfHeight,
                {pane.tangent.x * pane.halfWidth, pane.tangent.y * pane.halfWidth},
                gain, pane.verticalSign, slot->second, pane.cornerUV, pane.acrossUV, pane.verticalUV };
        }
        return count;
    }

    struct LampDraw
    {
        float position[3], values[16];
        uintptr_t owner;
        uint32_t frame;
        uint16_t model;
        bool secondary, materialGain;
    };
    std::vector<LampDraw> lampDraws;
    struct LampOwner
    {
        uintptr_t entity;
        uint32_t slot;
        uint16_t model;
    };
    std::vector<LampOwner> lampOwners;
    auto& debugView = Upscaler::RayReflectionView;


    struct DamageOwner
    {
        uint32_t slot, triangles;
        uintptr_t texture;
        uint16_t model;
    };
    struct DamageDraw
    {
        uint32_t frame, triangles;
        uintptr_t texture;
        uint16_t model;
        float position[3];
        uint8_t values[56];
    };
    std::vector<DamageOwner> damageOwners;
    std::array<bool,4096> damageTriangleBuckets{};
    std::vector<DamageDraw> damageDraws;

    // The host and the ray scene can select different LODs in the same
    // frame. Match the live drawable, independently of mesh residency,
    // uploaded triangle counts and the helper's diffuse texture budget.
    struct PlateModel
    {
        uintptr_t group = 0;
        uint32_t frame = 0;
        std::vector<GtaIV::PlateBinding> bindings;
    };
    std::unordered_map<uint16_t,PlateModel> plateModels;
    const PlateModel* activePlates = nullptr;
    uint32_t plateFrame = 0, plateMatches = 0;

    void BeginPlateModel(EntityClass::Kind kind)
    {
        activePlates = nullptr;
        if (kind != EntityClass::Kind::Vehicle || !Protocol::IndependentCamera(debugView.load(),currentRasterOptions))
            return;
        const auto* target = RenderSkip::CurrentTarget();
        uint16_t model{};
        const float* place = nullptr;
        if (!target || std::strcmp(target,"_DEFERRED_GBUFFER_0_") || !EntityClass::CurrentModel(model,place)) return;
        const auto drawable = ReadDrawable(model);
        const auto group = drawable ? Read<uintptr_t>(drawable+8) : 0;
        if (!group) return;
        auto& entry = plateModels[model];
        const uint32_t frame = FrameHistory::Frame();
        if (entry.group != group || frame-entry.frame >= 60u)
        {
            entry.group = group;
            entry.frame = frame;
            entry.bindings.clear();
            const auto shaders = Read<uintptr_t>(group+8);
            const auto count = Read<uint16_t>(group+12);
            for (unsigned i=0; shaders && count<=512 && i<count; ++i)
            {
                const auto shader = Read<uintptr_t>(shaders+i*sizeof(uintptr_t));
                if (!shader || !EffectNamed(shader,"gta_vehicle_licenseplate_ext",true)) continue;
                Mesh m{};
                FindMaterialTextures(shader,m);
                const auto texture = [](uintptr_t tex) { return tex ? Read<uintptr_t>(tex+0x18) : 0; };
                if (m.grcTexture)
                    entry.bindings.push_back({texture(m.grcTexture),texture(m.plateLetters),
                        texture(m.normalTexture),texture(m.specTexture)});
            }
        }
        if (!entry.bindings.empty()) activePlates = &entry;
    }

    bool IsPlateDraw(IDirect3DDevice9* real)
    {
        if (!activePlates) return false;
        const auto sampler = [&](DWORD slot) -> uintptr_t {
            IDirect3DBaseTexture9* texture = nullptr;
            if (FAILED(real->GetTexture(slot,&texture)) || !texture) return 0;
            const auto key = reinterpret_cast<uintptr_t>(texture);
            texture->Release();
            return key;
        };
        const auto base = sampler(0), s5 = sampler(5), s6 = sampler(6);
        if (!base || (!s5 && !s6)) return false;
        const auto s2 = sampler(2), s4 = sampler(4);
        return std::ranges::any_of(activePlates->bindings,[&](const auto& plate) {
            return plate.Matches(base,s2,s4,s5,s6);
        });
    }

    void CaptureDamage(IDirect3DDevice9* real, uint32_t frame, UINT primitives)
    {
        if (!real || !damageTriangleBuckets[primitives & 4095u] || damageDraws.size() >= 256) return;
        DamageDraw draw{};
        const float* place = nullptr;
        if (!EntityClass::CurrentModel(draw.model,place) ||
            !std::ranges::any_of(damageOwners,[&](const DamageOwner& o) {
                return o.model == draw.model && o.triangles == primitives;
            })) return;
        IDirect3DVertexShader9* vs = nullptr;
        if (FAILED(real->GetVertexShader(&vs)) || !vs) return;
        const auto number = DrawCapture::ShaderNumber(vs,false);
        vs->Release();
        switch (number)
        {
        case 2459: case 2461: case 2465: case 2467: case 2469: case 2471:
        case 2475: case 2477: case 2481: case 2483: break;
        default: return;
        }
        BOOL enabled = FALSE;
        float weights[56]{};
        if (FAILED(real->GetVertexShaderConstantB(11,&enabled,1)) || !enabled ||
            FAILED(real->GetVertexShaderConstantF(208,weights,14))) return;
        IDirect3DBaseTexture9* texture = nullptr;
        if (FAILED(real->GetTexture(1,&texture)) || !texture) return;
        draw.texture = reinterpret_cast<uintptr_t>(texture);
        texture->Release();
        for (int i = 0; i < 56; ++i)
        {
            if (!std::isfinite(weights[i])) return;
            draw.values[i] = uint8_t(std::clamp(weights[i],0.f,1.f)*255.f + 0.5f);
        }
        draw.frame = frame;
        draw.triangles = primitives;
        std::copy_n(place,3,draw.position);
        damageDraws.push_back(draw);
    }

    void PublishDamage(Protocol::Shared& shared)
    {
        const auto frame = FrameHistory::Frame();
        std::erase_if(damageDraws,[frame](const DamageDraw& draw){ return frame - draw.frame > 1u; });
        auto& table = shared.Frame.Fx.Damage;
        std::memset(table,0,sizeof(table));
        for (size_t j = 0; j < damageOwners.size(); ++j)
        {
            const auto& owner = damageOwners[j];
            const auto& inst = shared.Instances[owner.slot];
            float best = 0.36f;
            for (const auto& draw : damageDraws)
            {
                if (owner.model != draw.model || owner.texture != draw.texture || owner.triangles != draw.triangles) continue;
                float score = float(frame - draw.frame)*0.08f;
                for (int a = 0; a < 3; ++a)
                {
                    float d = draw.position[a] - inst.Transform[a][3];
                    score += d*d;
                }
                if (!(score < best)) continue;
                best = score;
                std::memcpy(table[j],draw.values,sizeof(draw.values));
            }
        }
    }

    void CaptureDimmers(IDirect3DDevice9* real, uint32_t frame, bool mainPass, bool materialGain)
    {
        LampDraw sample{};
        sample.secondary = !mainPass;
        sample.materialGain = materialGain;
        const float* place = nullptr;
        float origin[4]{}, gain[4]{}, channels[15][4];
        if (!EntityClass::CurrentModel(sample.model, place)) sample.model = UINT16_MAX;
        if (materialGain)
        {
            // VS8 has only gWorldViewProj. Its c3 is a literal and PS8 c72
            // is dirtLevel. Use the draw placement and the lens material gain.
            if (!place || sample.model == UINT16_MAX) return;
            std::copy_n(place, 3, origin);
        }
        else if (FAILED(real->GetVertexShaderConstantF(3, origin, 1)) ||
                 FAILED(real->GetPixelShaderConstantF(72, gain, 1))) return;
        if (FAILED(real->GetVertexShaderConstantF(208, channels[0], 15))) return;
        for (int i = 0; i < 3; ++i)
        {
            if (!std::isfinite(origin[i])) return;
            sample.position[i] = origin[i];
        }
        if (!(gain[0] >= 0 && gain[0] <= 255)) return;
        sample.values[15] = gain[0];
        for (int i = 0; i < 15; ++i)
        {
            if (!(channels[i][0] >= 0 && channels[i][0] <= 255)) return;
            // These are HDR multipliers. Native vehicle draws reach 14-15
            // before the pixel shader applies c72 and the lens texture.
            sample.values[i] = channels[i][0];
        }
        sample.frame = frame;
        if (lampDraws.size() < 512) lampDraws.push_back(sample);
    }

    void PublishDimmers(Protocol::Shared& shared, const Snapshot* snapshot)
    {
        const auto frame = FrameHistory::Frame();
        std::erase_if(lampDraws, [frame](const auto& d) { return frame - d.frame > 2u; });
        if (!snapshot) return;
        auto& data = shared.Frame;
        struct Match { const LampDraw* draw; float distance2; };
        Match matches[std::extent_v<decltype(data.Fx.Dimmers)>]{};
        for (auto& draw : lampDraws)
        {
            // Bind once so a cached draw cannot migrate to a passing car
            // of the same model. Each draw supplies at most one owner.
            size_t row = lampOwners.size();
            // A bound draw can follow its car for two frames. Keep a
            // discontinuity check for teleports and recycled entity slots.
            float best = draw.owner ? 36.f : 2.25f;
            for (size_t j = 0; j < lampOwners.size(); ++j)
            {
                const auto& owner = lampOwners[j];
                if (draw.owner && draw.owner != owner.entity) continue;
                if (draw.model != UINT16_MAX && draw.model != owner.model) continue;
                const auto& inst = shared.Instances[owner.slot];
                float distance2 = 0.f;
                for (int k = 0; k < 3; ++k)
                {
                    const float delta = draw.position[k] - inst.Transform[k][3];
                    distance2 += delta * delta;
                }
                if (!(distance2 < best)) continue;
                row = j;
                best = distance2;
            }
            if (row == lampOwners.size()) continue;
            draw.owner = lampOwners[row].entity;
            // Keep the entire newest set, including channels that just
            // switched off. Prefer the main pass when both saw this car.
            auto& m = matches[row];
            if (!m.draw || frame - draw.frame < frame - m.draw->frame ||
                (draw.frame == m.draw->frame && (draw.secondary != m.draw->secondary ?
                    !draw.secondary : best < m.distance2)))
                m = {&draw, best};
        }
        static uint32_t lastReport = 0;
        static unsigned mainDraws = 0, secondaryDraws = 0, missing = 0, cached = 0, fromVehicle = 0;
        for (size_t j = 0; j < lampOwners.size(); ++j)
        {
            const auto* draw = matches[j].draw;
            auto& values = data.Fx.Dimmers[j];
            const auto& owner = lampOwners[j];
            // Use this frame's main draw when present. A reflection-only vehicle
            // can go indefinitely without one. Never freeze a previous blink
            // over a newer entity sample, including an all-dark set.
            if (!draw || draw->secondary || draw->frame != frame)
            {
                const auto it = std::ranges::find(snapshot->dimmers, owner.entity, &VehicleDimmers::entity);
                if (it != snapshot->dimmers.end() && it->model == owner.model)
                {
                    std::copy(it->channels.begin(), it->channels.end(), values);
                    values[15] = draw && !draw->materialGain ? draw->values[15] : 0.f;
                    ++fromVehicle;
                    continue;
                }
            }
            if (!draw)
            {
                ++missing;
                continue;
            }
            if (frame != draw->frame) ++cached;
            else if (draw->secondary) ++secondaryDraws;
            else ++mainDraws;
            std::memcpy(values, draw->values, sizeof(values));
        }
        if (frame - lastReport >= 120u)
        {
            if ((debugSceneLog || debugView.load() == 7u) && (mainDraws || fromVehicle || secondaryDraws || cached || missing))
                FusionLog::Write("RayTracing", "Lenses", "vehicle samples: %u main, %u entity, %u reflection, %u cached, %u missing\n",
                    mainDraws, fromVehicle, secondaryDraws, cached, missing);
            mainDraws = fromVehicle = secondaryDraws = missing = cached = 0;
            lastReport = frame;
        }
    }

    void PublishSigns(Protocol::Shared& shared, const Snapshot* snapshot)
    {
        PublishDimmers(shared, snapshot);
        PublishDamage(shared);
        PublishedPanes publishedPanes{};
        const auto windows = PublishWindows(shared.Frame, snapshot, publishedPanes);
        BindWindowLights(shared.Frame, snapshot ? snapshot->windows.get() : nullptr, publishedPanes);
        const auto frame = FrameHistory::Frame();
        unsigned matched = 0, transformed = 0, changed = 0, offscreenTracks = 0;
        for (size_t j = 0; j < link.signs.size(); ++j)
        {
            auto& out = shared.Emission[j];
            const auto previous = out;
            out = {};
            const auto& sign = link.signs[j];
            const auto it = link.signSamples.find(sign.key);
            const bool captured = it != link.signSamples.end() && !it->second.ambiguous;
            const bool visible = captured && it->second.frame == frame;
            // Keep the exact visible draw. Offscreen, publish current UVs and
            // gain even on motion-only frames. The helper compares both rows.
            if (visible)
                out = it->second.draw;
            else if (!ReadSignDraw(sign, out))
            {
                if (!captured || frame - it->second.frame > 180u) continue;
                out = it->second.draw;
            }
            if (!visible && snapshot && sign.track && sign.track <= snapshot->signUV.size())
            {
                const auto& uv = snapshot->signUV[sign.track - 1];
                if (uv != SignUV{})
                {
                    ++offscreenTracks;
                    std::copy_n(uv.begin(), 3, out.U);
                    std::copy_n(uv.begin() + 3, 3, out.V);
                }
            }
            ++matched;
            // Sampler animation can replace the image without changing either UV row.
            auto& texture = link.signTextures[j];
            const bool swapped = texture && texture != sign.key.texture;
            texture = sign.key.texture;
            if ((sign.display && frame - link.lastDisplayUpload <= 2u) || swapped ||
                (captured && it->second.changed && frame - it->second.changed <= 2u) ||
                std::memcmp(&previous, &out, offsetof(Protocol::EmissiveDraw, Active)) != 0)
            {
                out.Active = 2.f;
                ++changed;
            }
            if (out.U[0] != 1.f || out.U[1] || out.U[2] || out.V[0] || out.V[1] != 1.f || out.V[2])
                ++transformed;
        }
        for (const auto& display : link.displays)
        {
            if (!display.visibility.Hidden()) continue;
            auto& out = shared.Emission[display.row];
            out.Strength = 0.f;
            out.Active = 2.f;
        }
        static uint32_t lastSweep = 0;
        if (frame - lastSweep >= 120u)
        {
            std::erase_if(link.signSamples, [frame](const auto& pair) { return frame - pair.second.frame > 180u; });
            if (debugSceneLog)
                FusionLog::Write("RayTracing", "Signs", "%u of %zu matched, %u with UV transforms, %u changing, %u offscreen tracks, %u window emitters\n",
                    matched, link.signs.size(), transformed, changed, offscreenTracks, windows);
            lastSweep = frame;
        }
    }

    // A breakable prop keeps the damaged backing under the live display.
    // Observe the deferred depth pass per placement. An omitted entity (a
    // reflection-only view, for example) does not imply a destroyed screen.
    void ObserveDisplay(IDirect3DDevice9* real, uint32_t frame, UINT primitives)
    {
        uint16_t model{};
        const float* place = nullptr;
        if (!EntityClass::CurrentModel(model,place) || !place) return;
        for (auto& display : link.displays)
        {
            if (display.model != model) continue;
            const auto& key = display.key;
            if (MakeSignKey(key.texture,key.primitives,place[0],place[1],place[2]) != key) continue;
            IDirect3DBaseTexture9* sampler = nullptr;
            if (FAILED(real->GetTexture(0,&sampler)) || !sampler) continue;
            const bool surface = primitives == key.primitives && reinterpret_cast<uintptr_t>(sampler) == key.texture;
            sampler->Release();
            display.visibility.Observe(frame,surface);
        }
    }

    // Capture animated draws every frame. Only the global night factor at c45 is shared and sampled infrequently.
    void ObserveEmission(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT primitives)
    {
        const bool dxr = reflectionsEnabled.load(std::memory_order_relaxed);
        if (!dxr && !RenderSkip::pReflectionHistory) return;
        const uint32_t frame = FrameHistory::Frame();
        static uint32_t sampledFrame = 0;
        // The active traffic light is a 22-vertex disc drawn after fog.
        // The same shaders also draw textured quads and large additive batches.
        const bool signal = type == D3DPT_TRIANGLEFAN && primitives == 20;
        if (!frame || (!signal && type != D3DPT_TRIANGLELIST))
            return;
        const auto* target = RenderSkip::CurrentTarget();
        if (!signal && dxr && target && std::strcmp(target,"_DEFERRED_GBUFFER_0_") == 0)
        {
            auto* real = RageDirect3DDevice9::RealDevice(device);
            if (!real) return;
            if (!damageOwners.empty()) CaptureDamage(real,frame,primitives);
            if (!link.displays.empty()) ObserveDisplay(real,frame,primitives);
            if (!RenderSkip::pCameraTarget || !Protocol::IndependentCamera(debugView.load(),currentRasterOptions)) return;
            DWORD blend=0, src=0, dst=0;
            if (FAILED(real->GetRenderState(D3DRS_ALPHABLENDENABLE,&blend))) return;
            if (!blend)
            {
                if (IsPlateDraw(real))
                {
                    RenderSkip::decalTarget = RenderSkip::pCameraTarget(real,false);
                    RenderSkip::cameraAlbedo = RenderSkip::decalTarget != nullptr;
                    if (plateFrame != frame)
                    {
                        plateFrame = frame;
                        plateMatches = 0;
                        RenderSkip::albedoReplays = 0;
                    }
                    ++plateMatches;
                }
                return;
            }
            if (FAILED(real->GetRenderState(D3DRS_SRCBLEND,&src)) || src != D3DBLEND_SRCALPHA ||
                FAILED(real->GetRenderState(D3DRS_DESTBLEND,&dst)) || dst != D3DBLEND_INVSRCALPHA) return;
            IDirect3DPixelShader9* shader = nullptr;
            if (FAILED(real->GetPixelShader(&shader)) || !shader) return;
            const uint32_t psId = DrawCapture::ShaderNumber(shader,true);
            shader->Release();
            // Deferred projectors use gta_projtex_steep PS4 and gta_projtex PS4.
            // They draw clipped triangles, not particle quads.
            if (psId == 494u || psId == 505u)
                RenderSkip::decalTarget = RenderSkip::pCameraTarget(real,false);
            return;
        }
        if (!target) return;
        const bool mainPass = std::strcmp(target, "FullScreenCopy") == 0;
        auto* history = mainPass && RenderSkip::pReflectionHistory ? RenderSkip::pReflectionHistory(true) : nullptr;
        if (!history && (signal || !dxr)) return;
        if (!mainPass)
        {
            if (lampOwners.empty() || (std::strcmp(target, "REFLECTION_MAP_COLOUR") != 0 &&
                std::strcmp(target, "WATER_REFLECTION_COLOUR") != 0)) return;
            uint16_t model = 0;
            const float* place = nullptr;
            if (!EntityClass::CurrentModel(model, place) ||
                std::ranges::find(lampOwners, model, &LampOwner::model) == lampOwners.end()) return;
        }
        auto* real = RageDirect3DDevice9::RealDevice(device);
        IDirect3DPixelShader9* ps = nullptr;
        if (!real || FAILED(real->GetPixelShader(&ps)) || !ps)
            return;
        const auto number = DrawCapture::ShaderNumber(ps, true);
        // Preserve the original rotation, projection and depth test for narrow
        // particle textures, unlit flashes and non-quad mesh effects.
        if (dxr && mainPass && !signal && !RenderSkip::bSkipRage3D && RenderSkip::pCameraTarget &&
            (number == 0x219 || number == 0x21A || number == 0x21B || number == 0x21D || number == 0x226) &&
            Protocol::IndependentCamera(debugView.load(),currentRasterOptions))
        {
            ps->Release();
            DWORD enabled=0, src=0, dst=0, write=0, op=0;
            if (FAILED(real->GetRenderState(D3DRS_ALPHABLENDENABLE,&enabled)) || !enabled ||
                FAILED(real->GetRenderState(D3DRS_SRCBLEND,&src)) || src != D3DBLEND_SRCALPHA ||
                FAILED(real->GetRenderState(D3DRS_DESTBLEND,&dst)) || dst != D3DBLEND_INVSRCALPHA ||
                FAILED(real->GetRenderState(D3DRS_BLENDOP,&op)) || op != D3DBLENDOP_ADD ||
                FAILED(real->GetRenderState(D3DRS_ZWRITEENABLE,&write)) || write) return;
            if (number == 0x219 || number == 0x21A)
            {
                IDirect3DBaseTexture9* tex = nullptr;
                if (FAILED(real->GetTexture(0,&tex)) || !tex) return;
                D3DSURFACE_DESC d{};
                const bool strip = tex->GetType() == D3DRTYPE_TEXTURE &&
                    SUCCEEDED(static_cast<IDirect3DTexture9*>(tex)->GetLevelDesc(0,&d)) &&
                    (d.Width >= 4u*d.Height || d.Height >= 4u*d.Width);
                tex->Release();
                if (!strip) return;
            }
            RenderSkip::effectTarget = RenderSkip::pCameraTarget(real,true);
            return;
        }
        if (history && !signal && RenderSkip::pVehicleGlassHistory && DrawCapture::VehicleGlassShader(ps))
        {
            ps->Release();
            RenderSkip::glassHistory = RenderSkip::pVehicleGlassHistory(real);
            return;
        }
        ps->Release();
        if (signal)
        {
            if (number != 0x11B) return;
            IDirect3DVertexShader9* vs = nullptr;
            if (FAILED(real->GetVertexShader(&vs)) || !vs) return;
            const auto vertex = DrawCapture::ShaderNumber(vs, false);
            vs->Release();
            DWORD write = 0, test = 0;
            if (vertex == 0x8D3 && SUCCEEDED(real->GetRenderState(D3DRS_ZWRITEENABLE, &write)) && write &&
                SUCCEEDED(real->GetRenderState(D3DRS_ALPHATESTENABLE, &test)) && test)
                RenderSkip::lensHistory = history;
            return;
        }
        if (number >= 670 && number <= 672)
        {
            RenderSkip::lensHistory = history;
            if (dxr) CaptureDimmers(real, frame, mainPass, false);
            return;
        }
        if (number == 676)
        {
            IDirect3DVertexShader9* vs = nullptr;
            if (FAILED(real->GetVertexShader(&vs)) || !vs) return;
            const auto vertex = DrawCapture::ShaderNumber(vs, false);
            vs->Release();
            if (vertex == 2690)
            {
                RenderSkip::lensHistory = history;
                if (dxr) CaptureDimmers(real, frame, mainPass, true);
            }
            return;
        }
        if (!dxr || !mainPass) return;
        // Forward colour variants with TextureSampler at s0 and emissiveMultiplier at c66.
        bool knownShader = true;
        switch (number)
        {
        case 167: case 168: case 176: case 177:
        case 179: case 180: case 188: case 189:
        case 191: case 192: case 200: case 201:
        case 203: case 204: case 211: case 212:
        case 214: case 215: case 222: case 223:
        case 380: case 381: case 388: case 389:
        case 391: case 392: case 399: case 400:
            break;
        default:
            knownShader = false;
        }
        DWORD enabled, dst, op, src, depth, write, channels;
        uint32_t blend = 0;
        if (SUCCEEDED(real->GetRenderState(D3DRS_ALPHABLENDENABLE, &enabled)) && enabled &&
            SUCCEEDED(real->GetRenderState(D3DRS_DESTBLEND, &dst)) && (dst == D3DBLEND_ONE || (!knownShader && dst == D3DBLEND_INVSRCALPHA)) &&
            SUCCEEDED(real->GetRenderState(D3DRS_BLENDOP, &op)) && op == D3DBLENDOP_ADD &&
            SUCCEEDED(real->GetRenderState(D3DRS_ZENABLE, &depth)) && depth &&
            SUCCEEDED(real->GetRenderState(D3DRS_ZWRITEENABLE, &write)) && !write &&
            SUCCEEDED(real->GetRenderState(D3DRS_COLORWRITEENABLE, &channels)) && (channels & 7u) &&
            SUCCEEDED(real->GetRenderState(D3DRS_SRCBLEND, &src)))
        {
            if (src == D3DBLEND_SRCALPHA) blend = dst == D3DBLEND_ONE ? Protocol::Additive : ObservedAlpha;
            if (src == D3DBLEND_ONE && dst == D3DBLEND_ONE) blend = Protocol::UnscaledAdditive;
        }
        if (knownShader || blend) ObserveSign(real, primitives, frame, knownShader, blend);
        if (frame % 30 != 0 || sampledFrame == frame) return;
        if (number != 167 && number != 168 && number != 176 && number != 177 && number != 203 && number != 204 &&
            number != 211 && number != 212 && number != 380 && number != 381 && number != 388 && number != 389)
            return;
        float value[4]{};
        if (SUCCEEDED(real->GetPixelShaderConstantF(45, value, 1)) && std::isfinite(value[3]) && value[3] >= 0.0f && value[3] <= 1.0f)
        {
            capturedNightEmission.store(value[3], std::memory_order_relaxed);
            capturedNightAt.store(GetTickCount64(), std::memory_order_relaxed);
            sampledFrame = frame;
        }
    }

    float NightEmission()
    {
        const auto at = capturedNightAt.load(std::memory_order_relaxed);
        const float captured = capturedNightEmission.load(std::memory_order_relaxed);
        if (at && GetTickCount64() - at <= 10000 && captured >= 0.0f)
            return captured;
        if (!CClock::ms_nGameClockHours || !CClock::ms_nGameClockMinutes)
            return 0.0f;
        // If no night-emissive surface has been drawn recently, fade by the clock until the next real sample.
        const float hour = float(CClock::GetHours()) + float(CClock::GetMinutes()) / 60.0f;
        const float dusk = std::clamp((hour - 18.0f) / 2.0f, 0.0f, 1.0f);
        const float dawn = 1.0f - std::clamp((hour - 6.0f) / 2.0f, 0.0f, 1.0f);
        return (std::max)(dusk, dawn);
    }

    // CE scrollbars.dat renderer. At 0xC85946 the game has emitted one straight
    // run of dots and has not advanced its polyline cursor yet. The same stack
    // buffer accumulates dots until 0xD670B0 draws the board or flushes at 1820.
    // Copy only the live column masks. Never retain pointers into the draw.
    struct TickerCapture
    {
        Protocol::TickerData data{};
        Protocol::TickerCursor cursor{};
        uint32_t frame{};
    };
    thread_local TickerCapture tickers, reflectedTickers;
    thread_local bool reflectionOnlyBoard = false;

    // CE tests the board sphere before generating the current glyphs. Let
    // nearby rejected boards run through the native text formatter for DXR.
    void SelectReflectedTicker(SafetyHookContext& regs) noexcept
    {
        reflectionOnlyBoard = false;
        if (regs.eax || !reflectionsEnabled.load(std::memory_order_relaxed)) return;
        const fusionfix::shadows::FloatingPointState fp;
        float origin[3];
        if (!Copy(origin, regs.edi + 0x30, sizeof(origin)) || !(Read<float>(regs.edi + 0x44) > 0.f)) return;
        const auto& eye = currentFrame.EyePosition;
        const float dx = origin[0]-eye[0], dy = origin[1]-eye[1], dz = origin[2]-eye[2];
        const float radius = activeRadius.load(std::memory_order_relaxed);
        if (dx*dx + dy*dy + dz*dz <= radius*radius)
        {
            reflectionOnlyBoard = true;
            regs.eax = 1;
        }
    }

    // Visible runs get first use of the fixed shader buffers. Keep each
    // offscreen segment intact when relocating its column mask.
    void AppendReflectedTickers(Protocol::TickerData& dst, const Protocol::TickerData& src)
    {
        for (uint32_t i = 0; i < src.Count && dst.Count < Protocol::MaxTickerRuns; ++i)
        {
            auto run = src.Runs[i];
            const uint32_t first = run.Range & 0xffffu, count = run.Range >> 16;
            if (count > Protocol::MaxTickerColumns - dst.Columns) continue;
            run.Range = dst.Columns | (count << 16);
            dst.Runs[dst.Count++] = run;
            for (uint32_t j = 0; j < count; ++j)
            {
                const auto mask = src.Masks[first + j];
                dst.Masks[dst.Columns++] = mask;
                dst.Dots += std::popcount(unsigned(mask));
            }
        }
    }

    void CaptureTickerRun(uintptr_t sp, TickerCapture& capture) noexcept
    {
        const auto runIndex = Read<uint32_t>(sp + 0x44);
        const auto board = Read<uintptr_t>(sp + 0x34);
        const auto columns = Read<uint32_t>(sp + 0x48);
        const auto count = Read<uint32_t>(sp + 0x50);
        auto& data = capture.data;
        if (!board || runIndex >= 32 || !columns || columns > Protocol::MaxTickerColumns - data.Columns ||
            count > 0x71c || data.Count >= Protocol::MaxTickerRuns ||
            Read<uintptr_t>(sp + 0x20) != sp + 0xc4 + runIndex * 16)
            return;

        const auto first = capture.cursor.Advance(board,runIndex,count);

        Protocol::TickerRun run{};
        const uintptr_t start = sp + 0xc0 + runIndex * 16;
        float end[3];
        if (!Copy(run.Origin, start, sizeof(run.Origin)) || !Copy(end, start + 16, sizeof(end)))
            return;
        for (int i = 0; i < 3; ++i)
        {
            if (!(std::abs(run.Origin[i]) < 10000.f && std::abs(end[i]) < 10000.f)) return;
            run.Step[i] = (end[i] - run.Origin[i]) / float(columns);
        }
        run.RowPitch = Read<float>(board + 0x20) * 0.2f;
        const float dx = run.Step[0], dy = run.Step[1];
        const float length2 = dx * dx + dy * dy;
        if (!(run.RowPitch > 0.005f && run.RowPitch < 10.f && length2 > 1e-6f && length2 < 100.f)) return;
        run.Range = data.Columns | (columns << 16);
        // CE interpolates the top edge by column, then subtracts row * pitch
        // from Z. Preserve the game's glyphs, gaps, scrolling phase and blink.
        uint32_t dots = 0;
        for (uint32_t i = first; i < count; ++i)
        {
            float dot[3];
            if (!Copy(dot, sp + 0x2d0 + i * 16, sizeof(dot)))
            {
                std::memset(data.Masks + data.Columns, 0, columns);
                return;
            }
            if (Protocol::StoreTickerDot(run,dot,data.Masks)) ++dots;
        }
        data.Dots += dots;
        data.Runs[data.Count++] = run;
        data.Columns += columns;
    }

    // CE flushes each board with five pointer arguments and clears its dot
    // count on return. Scope the replay to this call, including SSR-only mode.
    using TickerBatch = void (__cdecl*)(void*, void*, uint32_t*, void*, void*);
    TickerBatch drawTickerBatch = nullptr;

    void __cdecl DrawTickerWithHistory(void* dots, void* colors, uint32_t* count, void* right, void* up)
    {
        auto& capture = reflectionOnlyBoard ? reflectedTickers : tickers;
        capture.cursor = {};
        if (reflectionOnlyBoard)
        {
            reflectionOnlyBoard = false;
            if (count) *count = 0;
            return;
        }
        auto* saved = RenderSkip::tickerHistory;
        RenderSkip::tickerHistory = count && *count && RenderSkip::pReflectionHistory ? RenderSkip::pReflectionHistory(false) : nullptr;
        drawTickerBatch(dots, colors, count, right, up);
        RenderSkip::tickerHistory = saved;
    }

    void ObserveTicker(SafetyHookContext& regs) noexcept
    {
        if (!reflectionsEnabled.load(std::memory_order_relaxed)) return;
        const fusionfix::shadows::FloatingPointState fp;
        const auto frame = FrameHistory::Frame();
        auto& capture = reflectionOnlyBoard ? reflectedTickers : tickers;
        if (capture.frame != frame)
        {
            capture.data.Count = capture.data.Columns = capture.data.Dots = 0;
            std::memset(capture.data.Masks, 0, sizeof(capture.data.Masks));
            capture.cursor = {};
            capture.frame = frame;
        }
        CaptureTickerRun(regs.esp, capture);
    }

    void FillFrameData(Protocol::FrameData& out, const Snapshot* snapshot)
    {
        out = currentFrame;
        out.NightEmission = NightEmission();
        out.Fx = {};
        out.Fx.WaterWind[0] = 0.93f;
        out.Fx.WaterWind[1] = 0.37f;
        out.Fx.WaterWind[2] = currentFrame.Fx.WaterWind[2];
        {
            std::lock_guard lock(blastMutex);
            std::memcpy(out.Fx.Blasts,blastEvents,sizeof(blastEvents));
        }
        out.Fx.Debug = currentFrame.Fx.Debug;
        out.Fx.Paint = currentFrame.Fx.Paint;
        out.Fx.Paint.DisabledQuality = disabledQuality.load(std::memory_order_relaxed);
        out.Fx.DisabledOptimizations = disabledOptimizations.load(std::memory_order_relaxed);
        out.LegacyFog = legacyFog.load(std::memory_order_relaxed);
        {
            std::lock_guard lock(editorMutex);
            static uint32_t serial = 0;
            static uint32_t view = 0;
            if (serial != editSerial || view != out.Fx.Debug)
            {
                out.Flags |= Protocol::ReflectionFlags::ResetCache;
                out.Flags &= ~Protocol::ReflectionFlags::HistoryValid;
                serial = editSerial;
                view = out.Fx.Debug;
            }
            for (const auto& light : editedLights)
                if (light.Shape) out.Fx.Area[out.Fx.Areas++] = light;
        }
        const auto time = out.WaterTimeMs;
        static uint32_t lastTime = 0;
        static float retained[3]{};
        const float ground = std::clamp(out.Wetness, 0.f, 1.f);
        const float rain = currentFrame.Fx.Rain[3];
        const float dt = float(time - lastTime) * 0.001f;
        const float drySeconds[] = {85.f, 38.f, 60.f};
        for (int i = 0; i < 3; ++i)
        {
            const float target = i ? rain : ground;
            if (!lastTime || dt > 5.f || !(out.Flags & Protocol::ReflectionFlags::HistoryValid))
                retained[i] = i ? (std::max)(ground,rain) : ground;
            retained[i] = (std::max)(target, retained[i] - dt / drySeconds[i]);
            out.Fx.Rain[i] = retained[i];
        }
        out.Fx.Rain[3] = rain;
        lastTime = time;
        Protocol::SetMaterialInputs(out,HasSubmission(out.FrameIndex) ? renderedScene.signals : SignalRows());
        if (tickers.frame == FrameHistory::Frame() && tickers.data.Count)
            out.Tickers = tickers.data;
        if (reflectedTickers.frame == FrameHistory::Frame() && reflectedTickers.data.Count)
            AppendReflectedTickers(out.Tickers, reflectedTickers.data);
        out.Tickers.LensReplayMask = Protocol::TickerStyle | (RenderSkip::lensReplays ? 1u : 0u) | (RenderSkip::signalReplays ? 2u : 0u) |
            (RenderSkip::sirenReplays ? 4u : 0u);
        if (debugSceneLog)
        {
            static uint64_t nextEmissionLog = 0;
            const auto now = GetTickCount64();
            if (now >= nextEmissionLog)
            {
                const auto capturedAt = capturedNightAt.load(std::memory_order_relaxed);
                FusionLog::Write("RayTracing", "Emission", "night factor %.3f (%s)\n", out.NightEmission,
                    capturedAt && now - capturedAt <= 10000 ? "game shader" : "clock fallback");
                nextEmissionLog = now + 10000;
            }
        }
        // The exterior fog volume and directional shadows have no receivers
        // in a closed room. Keep ambient, emissive and local lighting active.
        if (snapshot && snapshot->enclosedInterior && out.InteriorFactor >= 0.99f &&
            Protocol::IndependentCamera(out.Fx.Debug,currentRasterOptions))
        {
            out.FogDensity = out.FogLightDensity = 0.f;
            out.Flags &= ~Protocol::ReflectionFlags::Fog;
            out.SunIntensity = 0.f;
        }
        FillLights(out,snapshot);
        // Retain off-screen casters of visible lights across the next collection.
        std::lock_guard lock(priorityCameraMutex);
        priorityCasters.clear();
        if (priorityCamera.adaptive && (out.Flags & Protocol::ReflectionFlags::LocalShadows))
        {
            for (uint32_t i = 0; i < out.LightCount && priorityCasters.size() < 48; ++i)
            {
                const auto& l = out.Lights[i];
                if (!(l.InverseRadius > 0) || !(l.Flags & (Protocol::LightFlags::Lamp |
                    Protocol::LightFlags::Vehicle | Protocol::LightFlags::Window | Protocol::LightFlags::Spot))) continue;
                const float r = (std::min)(32.f, 1.f / l.InverseRadius);
                WorldBox volume{};
                for (int a = 0; a < 3; ++a)
                {
                    volume.min[a] = l.Position[a] - r;
                    volume.max[a] = l.Position[a] + r;
                }
                if (volume.Intersects(priorityCamera.frustum))
                    priorityCasters.push_back({{l.Position[0], l.Position[1], l.Position[2]}, r*r});
            }
        }
    }

    // Off-camera meshes can still cast shadows or appear in glass.
    constexpr RenderScene::PoseCadence poseCadence{32.f,55.f,0.12f,2,4,4};

    uint64_t PosePhase(const Instance& inst)
    {
        return (inst.flags & Protocol::InstanceFlags::Ped) ?
            SceneSkin::PosePhase(uint32_t(inst.owner), inst.dynamicMeshId) : inst.dynamicMeshId;
    }

    // Retain the acknowledged instance table and texture assignments while only transforms
    // and poses change. Validate the entire dynamic prefix before touching shared memory.
    bool PublishMotion(Protocol::Shared& shared, const Snapshot& next)
    {
        const auto& old = *link.sent;
        if (next.missingOwners != old.missingOwners || next.world != old.world || next.instances.size() != old.instances.size() ||
            next.instances.size() != link.dynamicSlots.size() || next.includeBuildings != old.includeBuildings ||
            next.enclosedInterior != old.enclosedInterior || next.swapRevision != old.swapRevision)
            return false;
        // Preserve admission priority on full packets, but match surviving slots independently of distance.
        auto order = [](const auto& instances)
        {
            std::vector<size_t> indices(instances.size());
            std::iota(indices.begin(), indices.end(), size_t{0});
            auto key = [&](size_t i)
            {
                const auto& item = instances[i];
                return std::tuple{ item.owner, item.part, item.mesh->id, item.dynamicMeshId };
            };
            std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return key(a) < key(b); });
            return indices;
        };
        std::vector<size_t> before, after;
        auto& remapped = link.remappedSlots;
        const bool indexed = !(shared.Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::InstanceIndex);
        const auto hash = [](const Instance& item)
        {
            return DxrScene::InstanceIndex::Hash(item.mesh->id, item.owner, item.part, item.dynamicMeshId);
        };
        const bool sameOrder = std::equal(old.instances.begin(), old.instances.end(), next.instances.begin(),
            [](const Instance& a, const Instance& b) { return a.owner == b.owner && a.part == b.part && a.mesh == b.mesh; });
        if (!sameOrder)
        {
            ++link.remapAttempts;
            if (indexed)
            {
                link.motionIndex.Reset(old.instances.size());
                for (size_t j = old.instances.size(); j-- > 0;)
                    link.motionIndex.Insert(hash(old.instances[j]), j);
            }
            else
            {
                before = order(old.instances);
                after = order(next.instances);
            }
            remapped.resize(link.dynamicSlots.size());
        }
        size_t bytes = 0;
        std::optional<std::unordered_set<uint64_t>> posed;
        const bool indexPoses = !(shared.Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::MeshMembership);
        if (!indexPoses) posed.emplace();
        bool poseIndexReady = false;
        for (size_t k = 0; k < next.instances.size(); ++k)
        {
            const size_t i = sameOrder || indexed ? k : after[k];
            const auto& a = next.instances[i];
            size_t j = i;
            if (!sameOrder)
            {
                if (indexed)
                {
                    // Match the stable sort key exactly. Consume one old slot
                    // per occurrence, then validate all material fields below.
                    j = link.motionIndex.Find(hash(a), true, [&](size_t candidate)
                    {
                        const auto& item = old.instances[candidate];
                        return item.owner == a.owner && item.part == a.part &&
                            item.mesh->id == a.mesh->id && item.dynamicMeshId == a.dynamicMeshId;
                    });
                    if (j == DxrScene::InstanceIndex::Missing) return false;
                }
                else j = before[k];
                remapped[i] = link.dynamicSlots[j];
            }
            const auto& b = old.instances[j];
            if (a.placementSet != b.placementSet || a.incomplete != b.incomplete ||
                a.owner != b.owner || a.part != b.part || a.mesh != b.mesh || a.flags != b.flags || a.dynamicMeshId != b.dynamicMeshId ||
                a.signTrack != b.signTrack || a.deform != b.deform || a.playerHead != b.playerHead || a.lensGlass != b.lensGlass ||
                a.reflectorOptics != b.reflectorOptics ||
                a.overrideTexture != b.overrideTexture || a.detailedTexture != b.detailedTexture || a.closeTexture != b.closeTexture ||
                a.surfaceOverride != b.surfaceOverride || a.colorRgb8 != b.colorRgb8)
                return false;
            if (link.dynamicSlots[j] == UINT32_MAX || !a.dynamicMeshId) continue;
            if (!a.palette || a.palette->empty()) return false;
            if (indexPoses)
            {
                if (!poseIndexReady)
                {
                    link.poseIndex.Reset(next.instances.size());
                    poseIndexReady = true;
                }
                const auto key = DxrScene::InstanceIndex::Hash(a.dynamicMeshId, 0);
                if (link.poseIndex.Find(key, false, [&](size_t slot)
                    { return next.instances[slot].dynamicMeshId == a.dynamicMeshId; }) != DxrScene::InstanceIndex::Missing)
                    return false;
                link.poseIndex.Insert(key, i);
            }
            else if (!posed->insert(a.dynamicMeshId).second) return false;
            bytes += sizeof(Protocol::Geometry) + a.palette->size() * sizeof(SkinMatrix);
            if (bytes > Protocol::GeometryCapacity) return false;
        }
        if (!sameOrder)
        {
            link.dynamicSlots.swap(remapped);
            ++link.remapSuccesses;
        }
        size_t written = 0;
        for (size_t i = 0; i < next.instances.size(); ++i)
        {
            if (link.dynamicSlots[i] == UINT32_MAX) continue;
            const auto& inst = next.instances[i];
            auto& out = shared.Instances[link.dynamicSlots[i]];
            if (out.ResidencyOnly()) continue;
            if (std::memcmp(out.Transform, inst.objectToWorld, sizeof(out.Transform)))
                std::memcpy(out.Transform, inst.objectToWorld, sizeof(out.Transform));
            out.Contact = inst.part ? 0u : inst.contact;
            out.WaterZ = inst.waterZ;
            if (!inst.dynamicMeshId) continue;
            auto cost = link.meshCosts.find(inst.dynamicMeshId);
            if (cost != link.meshCosts.end() &&
                !poseCadence.Due(shared.Frame,inst.objectToWorld,PosePhase(inst),cost->second.lastPoseFrame)) continue;
            const Protocol::Geometry record{ inst.dynamicMeshId, uint32_t(inst.mesh->positions.size()),
                uint32_t(inst.mesh->indices.size()), Protocol::GeometryFlags::Dynamic | Protocol::GeometryFlags::VertexUpdate |
                (inst.deform ? Protocol::GeometryFlags::Deform : 0u), uint32_t(inst.palette->size()) };
            RenderScene::MeshView source;
            source.palette = RenderScene::Raw(*inst.palette);
            if (!RenderScene::AppendGeometry(shared,written,record,source)) return false;
            if (cost != link.meshCosts.end()) cost->second.lastPoseFrame = shared.Frame.FrameIndex;
        }
        shared.GeometryBytes = static_cast<uint32_t>(written);
        shared.MotionOnly = 1;
        ++link.fastPackets;
        return true;
    }

    void Publish(uint32_t helperGeneration, bool sceneActive)
    {
        if (!sceneActive)
        {
            renderedScene.snapshot.reset();
            renderedScene.serial = 0;
            reflectionsEnabled.store(false);
            helperReady.store(false);
            helperUnavailable.store(false);
            if (link.tried)
            {
                link.Close();
                link.ResetTransfers();
                reportedTextureCount.store(0, std::memory_order_relaxed);
                reportedTextureBytes.store(0, std::memory_order_relaxed);
            }
            return;
        }
        static const CpuScopes::Id publishId("DXR.Publish");
        const CpuScopes::Scope publishScope(publishId);
        if (!link.Open())
            return;
        auto& shared = *link.shared;
        if (link.generation != helperGeneration || shared.Signature != Protocol::Magic)
        {
            link.generation = helperGeneration;
            link.acknowledged = 0;
            link.sceneEpoch = 0;
            link.ResetTransfers();
            link.reported = false;
            helperReady.store(false);
            helperUnavailable.store(false);
            std::memset(&shared, 0, offsetof(Protocol::Shared, Instances));
            shared.Signature = Protocol::Magic;
        }
        if (shared.Result == Protocol::Status::Unsupported || shared.Result == Protocol::Status::Failed)
        {
            helperReady.store(false);
            helperUnavailable.store(true);
            reflectionsEnabled.store(false);
            if (!link.reported)
            {
                link.ResetTransfers();
                reportedTextureCount.store(0, std::memory_order_relaxed);
                reportedTextureBytes.store(0, std::memory_order_relaxed);
                FusionLog::Write("RayTracing", "Link", "Helper status %u. See the upscaler helper log.\n", uint32_t(shared.Result));
            }
            link.reported = true;
            return;
        }
        helperReady.store(shared.Result == Protocol::Status::Ready);

        const bool matched = HasSubmission(currentFrame.FrameIndex) && renderedScene.snapshot;
        if (matched) ++matchedFrames;
        else ++unmatchedFrames;
        auto snapshot = matched ? renderedScene.snapshot : published.load();
        // Refinement also needs the original indexed stream when visibility
        // falls back to TLAS rays.
        const auto view = currentFrame.Fx.Debug;
        shared.RecordFrames = view >= Protocol::RasterView ? recordFrames.load() : 0u;
        static auto detailPref = FusionFixSettings.GetRef("PREF_RT_GEOMETRY");
        const bool detail = Protocol::IndependentCamera(view,currentRasterOptions) && (!detailPref || detailPref->get()!=0);
        const bool raster = detail || Protocol::NeedsRasterGeometry(view,currentRasterOptions,shared.RecordFrames != 0);
        // A recording needs a fresh resource stream, including unchanged textures.
        constexpr uint32_t captureEpoch = 0x40000000u;
        const uint32_t epoch = (snapshot ? snapshot->sceneEpoch : 0) |
            (raster ? Protocol::RasterEpoch : 0u) | (detail ? Protocol::DetailEpoch : 0u) |
            (shared.RecordFrames ? captureEpoch : 0u);
        const bool sceneChanged = epoch != link.sceneEpoch;
        if (sceneChanged)
        {
            link.ResetTransfers();
            spriteDraws.clear();
            damageOwners.clear();
            activePlates = nullptr;
            plateModels.clear();
            damageDraws.clear();
            lampDraws.clear();
            lampOwners.clear();
            link.acknowledged = shared.SeenSerial;
            link.sceneEpoch = epoch;
        }

        // Always update per-frame camera, sky, sun and light parameters when reflections are active.
        // Keep captured managed textures alive through all uploads and early exits.
        struct ReleaseSprites { ~ReleaseSprites() { spriteDraws.clear(); DistantTraffic::retained.clear(); } } releaseSprites;
        FillFrameData(shared.Frame,snapshot.get());
        shared.WaterMap = snapshot ? snapshot->water : RenderScene::WaterGrid{};
        shared.NearWaterMap = snapshot ? snapshot->nearWater : RenderScene::WaterGrid{};
        static auto detailDebug = FusionFixSettings.GetRef("PREF_RT_GEOM_DBG");
        shared.Frame.Fx.Paint.DisabledQuality &= ~Protocol::GeometryDebug;
        if (detail && detailDebug && detailDebug->get())
            shared.Frame.Fx.Paint.DisabledQuality |= Protocol::GeometryDebug;
        if (profileRays.load()) shared.Frame.Flags |= Protocol::ReflectionFlags::Profile;
        shared.Frame.BlasBudgetMiB = blasBudgetMiB.load(std::memory_order_relaxed);
        shared.Frame.SceneEpoch = epoch;
        const bool standaloneCamera = Protocol::IndependentCamera(view,currentRasterOptions);
        shared.Frame.Sampling = standaloneCamera ? cameraSampling.load() : 0u;
        shared.Frame.CameraBudgetMs = standaloneCamera ? (view == 21u ? hybridBudgetMs.load() : pathBudgetMs.load()) : 0u;
        if ((shared.Frame.Flags & Protocol::ReflectionFlags::Profile) && shared.Frame.FrameIndex%60u==0u && standaloneCamera)
        {
            // BindWindowLights clears provisional outdoor fills that cannot
            // be associated with a pane. Retain the source mask for analysis
            // without putting adapter-specific tags into the renderer ABI.
            uint32_t mask[8]{};
            static_assert(Protocol::MaxLights==256);
            for (unsigned i=0;i<shared.Frame.LightCount;++i)
                if (shared.Frame.Lights[i].Flags & Protocol::LightFlags::Window)
                    mask[i/32]|=1u<<(i&31u);
            FusionLog::Write("Upscaler","Game","D3D9 pane_frame=%u epoch=%u eye_z=%.3f mask0=%u mask1=%u mask2=%u mask3=%u mask4=%u mask5=%u mask6=%u mask7=%u",
                shared.Frame.FrameIndex,epoch,shared.Frame.EyePosition[2],mask[0],mask[1],mask[2],mask[3],mask[4],mask[5],mask[6],mask[7]);
        }
        shared.RasterDisabled = currentRasterOptions;
        if (snapshot && link.sent && (snapshot->includeBuildings != link.sent->includeBuildings ||
            snapshot->enclosedInterior != link.sent->enclosedInterior ||
            snapshot->swapRevision != link.sent->swapRevision))
        {
            shared.Frame.Flags |= Protocol::ReflectionFlags::ResetCache;
            shared.Frame.Flags &= ~Protocol::ReflectionFlags::HistoryValid;
        }
        ++shared.FrameSerial;

        const auto now = GetTickCount64();
        bool costsChanged = false;
        if (link.acknowledged != shared.SeenSerial)
        {
            link.acknowledged = shared.SeenSerial;
            if (link.auditSubmitted && shared.SeenSerial == link.auditSerial)
            {
                FusionLog::Write("RayTracing", "Coverage", "serial %u, DX12 placed %u/%u\n",
                    link.auditSerial, shared.BuiltInstances, link.auditSubmitted);
                link.auditSubmitted = 0;
            }
            // Cap per-frame BLAS uploads at 48 meshes so initial scene streaming and teleports
            // stay well below the 2-second Windows GPU TDR limit during initial uploads.
            constexpr uint32_t RuntimeMaxNewMeshes = 48u;
            if (shared.MeshResultCount != 0)
                link.newMeshLimit = (std::min)(link.newMeshLimit + Connection::StartupMeshBatchStep, RuntimeMaxNewMeshes);
            for (uint32_t i = 0; i < (std::min)(shared.MeshResultCount, Protocol::MaxNewMeshes); ++i)
            {
                const auto& result = shared.MeshResults[i];
                auto& cost = link.meshCosts[result.Id];
                costsChanged |= cost.bytes != result.RequiredBytes;
                cost.bytes = result.RequiredBytes;
                cost.lastSeen = now;
                if (!result.Resident)
                {
                    cost.admitted = 0;
                    // The preceding build can defer allocations while retired BLAS still use its budget.
                    link.moreToSend |= result.RequiredBytes != UINT32_MAX;
                }
            }
        }
        constexpr uint64_t cacheSweepInterval = 10000;
        const bool sweepCaches = now >= link.nextCacheSweep;
        const bool retryTexture = link.nextTextureRetry && now >= link.nextTextureRetry;
        if (sweepCaches || retryTexture)
            std::erase_if(link.failedTextures, [now](const auto& entry) { return entry.second <= now; });
        if (sweepCaches)
        {
            if (debugSceneLog)
                FusionLog::Write("RayTracing", "Transfers", "motion-only %llu, full %llu, remapped %llu/%llu\n",
                    link.fastPackets, link.fullPackets, link.remapSuccesses, link.remapAttempts);
            if (debugSceneLog && link.lookupRequests)
                FusionLog::Write("RayTracing", "Transfers", "texture slots reused in packet %llu/%llu\n",
                    link.lookupHits, link.lookupRequests);
            link.lookupHits = link.lookupRequests = 0;
            if (debugSceneLog && link.textureDeltas)
                FusionLog::Write("RayTracing","Transfers","texture deltas %llu, %llu KiB\n",link.textureDeltas,link.deltaBytes/1024);
            if (debugSceneLog && (TargetReads::submitted || TargetReads::consumed || TargetReads::fallback))
                FusionLog::Write("RayTracing","Transfers","target copies submitted %u, consumed %u, synchronous fallback %u\n",
                    TargetReads::submitted,TargetReads::consumed,TargetReads::fallback);
            TargetReads::submitted = TargetReads::consumed = TargetReads::fallback = 0;
            link.textureDeltas = link.deltaBytes = 0;
            link.fastPackets = link.fullPackets = link.remapAttempts = link.remapSuccesses = 0;
            link.nextCacheSweep = now + cacheSweepInterval;
        }
        ConsumeTextureWrites(now);
        if (!link.moreToSend && std::ranges::any_of(link.textures, TextureChanged))
            link.moreToSend = true;
        // A sampler swap needs a new texture assignment. Ordinary UV animation keeps
        // using the no-upload and motion-only paths.
        if (!sceneChanged && !link.moreToSend && std::ranges::any_of(link.signs, [](const SignBinding& sign) {
                if (sign.display) return DisplayHeader(sign.parameter).d3d!=sign.key.texture;
                const auto texture = SignTexture(sign.key, sign.parameter, sign.material);
                if (!texture) return false;
                auto current = sign.key;
                current.texture = Read<uintptr_t>(texture + 0x18);
                if (auto it = link.signSamples.find(current); it != link.signSamples.end())
                    it->second.changed = FrameHistory::Frame();
                return true;
            }))
            link.moreToSend = true;
        // Horizon uploads use scene submissions, including motion-only packets.
        const auto previousHorizon = shared.FarHorizonSerial;
        {
            std::lock_guard lock(farHorizonMutex);
            if (farHorizonData.serial && shared.FarHorizonSerial != farHorizonData.serial)
            {
                const uint32_t vc = static_cast<uint32_t>((std::min)(farHorizonData.vertices.size(), Protocol::MaxFarVertices));
                const uint32_t ic = static_cast<uint32_t>((std::min)(farHorizonData.indices.size(), Protocol::MaxFarIndices));
                if (vc) std::memcpy(shared.FarVertices, farHorizonData.vertices.data(), vc * sizeof(Protocol::FarVertex));
                if (ic) std::memcpy(shared.FarIndices, farHorizonData.indices.data(), ic * sizeof(uint32_t));
                shared.FarVertexCount = vc;
                shared.FarIndexCount = ic;
                shared.FarHorizonSerial = farHorizonData.serial;
            }
        }
        const bool sameGeometry = snapshot == link.sent || (snapshot && link.sent && snapshot->geometrySerial &&
            snapshot->geometrySerial == link.sent->geometrySerial);
        // Never overwrite an unconsumed mesh or texture upload with a delta.
        if (!sceneChanged && link.sent && shared.Serial != shared.SeenSerial)
        {
            PublishSigns(shared,link.sent.get());
            return;
        }
        // Use the camera state from this draw list. A view switch must update
        // instance visibility even if all transforms and poses are unchanged.
        const bool hidePlayerHead = matched ? renderedScene.hidePlayerHead : (snapshot && snapshot->hidePlayerHead);
        const uint32_t paintFinish = VehiclePaintFinish();
        const bool sameProperties = paintFinish == link.paintFinish && hidePlayerHead == link.hidePlayerHead;
        if (sameProperties && !sceneChanged && sameGeometry && previousHorizon == shared.FarHorizonSerial &&
            !link.moreToSend && !costsChanged && !retryTexture)
        {
            // Give the helper a chance to publish completed page batches
            // while the camera and all producer transforms are stationary.
            if (const auto bytes = RefreshTextures(shared,now); bytes || (detail && !(shared.Frame.FrameIndex&3u)))
            {
                shared.GeometryBytes = 0;
                shared.TextureBytes = bytes;
                shared.MotionOnly = 1;
                ++shared.Serial;
            }
            PublishSigns(shared, snapshot.get());
            link.sent = std::move(snapshot);
            return;
        }

        if (sameProperties && snapshot && link.sent && !sceneChanged && !link.moreToSend && !costsChanged && !retryTexture &&
            !sweepCaches && PublishMotion(shared, *snapshot))
        {
            shared.TextureBytes = RefreshTextures(shared,now);
            ++shared.Serial;
            PublishSigns(shared, snapshot.get());
            link.sent = std::move(snapshot);
            return;
        }
        ++link.fullPackets;
        link.refresh.clear();
        link.refreshEffects = false;
        lampOwners.clear();
        damageOwners.clear();
        damageTriangleBuckets.fill(false);
        auto previousDisplays = std::move(link.displays);
        link.displays.clear();
        link.signs.clear();
        link.windowSlots.clear();
        link.dynamicSlots.assign(snapshot ? snapshot->instances.size() : 0, UINT32_MAX);
        const auto serial = shared.Serial + 1;
        link.nextTextureRetry = 0;
        TextureDecodeBudget decodeBudget;
        decodeBudget.reuse = !(shared.Frame.Fx.DisabledOptimizations & Protocol::PerfDisable::TextureLookups);
        // Detect teleports (> 25 m jump) or scene resets and activate a 14-frame burst upload window.
        {
            const float* eye = shared.Frame.EyePosition;
            bool teleported = sceneChanged;
            if (link.hasLastEyePos)
            {
                const float dx = eye[0] - link.lastEyePos[0];
                const float dy = eye[1] - link.lastEyePos[1];
                const float dz = eye[2] - link.lastEyePos[2];
                if (dx * dx + dy * dy + dz * dz > 25.0f * 25.0f)
                    teleported = true;
            }
            std::copy_n(eye, 3, link.lastEyePos);
            link.hasLastEyePos = true;
            if (teleported)
            {
                link.burstFrames = 14;
                link.newMeshLimit = 48u;
            }
            if (link.burstFrames > 0)
            {
                --link.burstFrames;
                decodeBudget.regular = 56;
                decodeBudget.close = 28;
            }
        }
        // Motion packets retain the last full membership. Within this build
        // the next generation marks only meshes that passed every budget.
        const auto nextGeneration = link.fullGeneration + 1;
        size_t bytes = 0;
        size_t texBytes = 0;
        uint32_t instances = 0;
        uint32_t newMeshes = 0;
        uint32_t freeWorldBytes = (shared.Frame.BlasBudgetMiB << 20) - Protocol::StorefrontBlasBudgetBytes;
        uint32_t freeStorefrontBytes = Protocol::StorefrontBlasBudgetBytes;
        uint32_t skippedByBudget = 0;
        // One full packet per interval. Motion-only packets reuse the membership.
        const bool audit = debugSceneLog && snapshot && now >= link.nextAudit;
        struct PacketAudit
        {
            uint32_t oversized = 0, deferred = 0, poseDeferred = 0, invalid = 0;
            uint32_t uv = 0, secondUV = 0, smooth = 0, eligible = 0, noNormal = 0;
            uint32_t diffuse = 0, diffuseRequested = 0, normal = 0, normalSources = 0;
            uint32_t spec = 0, specSources = 0, dynamic = 0;
            uint32_t normalRequests = 0, specRequests = 0;
            uint32_t skinned = 0, dented = 0, skinNormals = 0, dentNormals = 0, posedMaps = 0;
            std::array<uint32_t,D3DDECLTYPE_UNUSED> fallbackTypes{};
        } counts;
        link.moreToSend = false;
        using Budget = RenderScene::UploadBudget;
        using Sets = RenderScene::PlacementSets;
        using Reason = Sets::Reason;
        const auto lane = [](const Instance& inst) {
            return (inst.flags & Protocol::InstanceFlags::Ped) ? Budget::Actor :
                (inst.flags & Protocol::InstanceFlags::Vehicle) ? Budget::Rigid : Budget::World;
        };
        const float pressure = std::clamp(shared.Frame.EffectPressure,0.f,1.f);
        Budget uploads{};
        uploads.Begin(uint32_t(link.newMeshLimit*(1.f-pressure*0.75f)));
        link.placements.Begin(nextGeneration);
        // Decide readiness from the last acknowledged packet, before updating
        // admission. Sharing a newly sent mesh must not bypass the barrier.
        std::unordered_set<uint64_t> incoming;
        if (snapshot)
        {
            for (size_t i=0; i<snapshot->Size(); ++i)
            {
                const auto& inst = snapshot->At(i);
                const auto id = inst.dynamicMeshId ? inst.dynamicMeshId : inst.mesh->id;
                const auto known = link.meshCosts.find(id);
                const bool ready = known != link.meshCosts.end() && known->second.admitted == link.fullGeneration;
                if (!ready && incoming.insert(id).second) ++uploads.remaining[lane(inst)];
                if (inst.placementSet)
                {
                    auto& set = link.placements.Expect(inst.placementSet);
                    if (inst.incomplete) set.Reject(Reason::Source);
                    else if (!ready) set.Reject(Reason::Awaiting);
                }
            }
            for (const auto& [key,origin] : snapshot->missingOwners)
                link.placements.Missing(key,origin,shared.Frame.FrameIndex);
            if (snapshot->world && snapshot->worldCount < snapshot->world->size())
                for (auto k=snapshot->worldCount; k<snapshot->world->size(); ++k)
                    link.placements.Clip((*snapshot->world)[k].placementSet);
        }
        size_t remainingPoses = snapshot ? snapshot->poseBytes : 0;
        if (snapshot)
            for (size_t index = 0; index < snapshot->Size(); ++index)
            {
                const auto& instance = snapshot->At(index);
                auto* group = link.placements.Find(instance.placementSet);
                const auto reject = [&](Reason reason) {
                    if (group) group->Reject(reason);
                    if (audit)
                        FusionLog::Write("RayTracing","Coverage","serial %u instance %zu set %llx owner %08x model %u mesh %llx reason %s\n",
                            serial,index,instance.placementSet,uint32_t(instance.owner),unsigned(instance.modelIndex),
                            instance.dynamicMeshId ? instance.dynamicMeshId : instance.mesh->id,Sets::Name(reason));
                };
                const auto& mesh = *instance.mesh;
                const bool isDynamic = instance.dynamicMeshId && instance.palette && !instance.palette->empty() &&
                    (instance.deform || mesh.skin.size() == mesh.positions.size());
                const uint32_t boneCount = isDynamic ? uint32_t(instance.palette->size()) : 0u;
                // New bind streams share the packet with resident palettes.
                // Keep room for every pending update, even on a full upload.
                if (isDynamic)
                    remainingPoses -= (std::min)(remainingPoses, sizeof(Protocol::Geometry) + boneCount * sizeof(SkinMatrix));
                const uint64_t meshId = isDynamic ? instance.dynamicMeshId : mesh.id;
                const auto& posVec = mesh.positions;
                const bool allowNormals = !isDynamic || dynamicNormals;
                const bool hasNormals = allowNormals && !mesh.normals.empty() && mesh.normals.size() == posVec.size();
                const auto known = link.meshCosts.find(meshId);
                const bool firstInstance = known == link.meshCosts.end() || known->second.admitted != nextGeneration;
                auto& freeBytes = mesh.storefront ? freeStorefrontBytes : freeWorldBytes;
                uint32_t requiredBytes = 0;
                if (firstInstance)
                {
                    // Charge each unique BLAS once, including residents. Unselected residents can then be evicted.
                    requiredBytes = Protocol::BlasAlignment;
                    if (known != link.meshCosts.end())
                    {
                        known->second.lastSeen = now;
                        requiredBytes = known->second.bytes;
                    }
                    if (requiredBytes > freeBytes)
                    {
                        reject(Reason::Capacity);
                        ++skippedByBudget;
                        continue;
                    }
                }
                const bool newMesh = known == link.meshCosts.end() || known->second.admitted != link.fullGeneration;
                if (firstInstance && newMesh)
                {
                    const bool hasUvs = mesh.uvs.size() == posVec.size() && !mesh.uvs.empty();
                    const bool hasColors = mesh.colors.size() == posVec.size() && !mesh.colors.empty();
                    const uint32_t profile = (mesh.pbr >> 24) & 7u;
                    const bool atlasDetail = (mesh.surface & Protocol::SurfaceFlags::Pbr) && profile >= 1u && profile <= 4u;
                    const bool tangents = hasUvs && allowNormals && !mesh.storefront && !mesh.emissive &&
                        (mesh.normalTexture || atlasDetail || (mesh.surface & Protocol::SurfaceFlags::FlakeFinish));
                    const uint32_t geomFlags = (hasUvs ? Protocol::GeometryFlags::HasUvs : 0u) |
                        (hasUvs && mesh.unitUV ? Protocol::GeometryFlags::UnitUV : 0u) |
                        (hasColors ? Protocol::GeometryFlags::HasColors : 0u) |
                        (hasNormals ? Protocol::GeometryFlags::HasNormals : 0u) |
                        (tangents ? Protocol::GeometryFlags::Tangents : 0u) |
                        (mesh.emissive ? Protocol::GeometryFlags::Emissive : 0u) |
                        (mesh.cutout ? Protocol::GeometryFlags::Cutout : 0u) |
                        (isDynamic ? Protocol::GeometryFlags::Dynamic : 0u) |
                        (instance.deform ? Protocol::GeometryFlags::Deform : 0u) |
                        (mesh.storefront ? Protocol::GeometryFlags::Storefront : 0u);
                    const Protocol::Geometry record{
                        meshId, uint32_t(posVec.size()), uint32_t(mesh.indices.size()),
                        geomFlags, boneCount
                    };
                    const size_t payload = sizeof(record) + size_t(Protocol::GeometryPayload(record));
                    if (payload > Protocol::GeometryCapacity)
                    {
                        reject(Reason::Invalid);
                        ++counts.oversized;
                        continue;
                    }
                    const auto byteLimit = size_t(Protocol::GeometryCapacity * (1.f - pressure * 0.75f));
                    if ((newMeshes && bytes + payload > byteLimit) ||
                        payload + remainingPoses > Protocol::GeometryCapacity - bytes || !uploads.Admit(lane(instance),1))
                    {
                        reject(Reason::Upload);
                        ++counts.deferred;
                        link.moreToSend = true;
                        continue;
                    }
                    RenderScene::MeshView source{RenderScene::Raw(posVec),RenderScene::Raw(mesh.indices)};
                    if (hasUvs) source.uv = RenderScene::Raw(mesh.uvs);
                    if (hasColors) source.colors = RenderScene::Raw(mesh.colors);
                    if (hasNormals) source.normals = RenderScene::Raw(mesh.normals);
                    if (isDynamic)
                    {
                        if (!instance.deform) source.skin = RenderScene::Raw(mesh.skin);
                        source.palette = RenderScene::Raw(*instance.palette);
                    }
                    if (!RenderScene::AppendGeometry(shared,bytes,record,source))
                    {
                        reject(Reason::Invalid);
                        ++counts.invalid;
                        continue;
                    }
                    ++newMeshes;
                }
                else if (isDynamic && firstInstance &&
                    poseCadence.Due(shared.Frame,instance.objectToWorld,PosePhase(instance),known->second.lastPoseFrame))
                {
                    const Protocol::Geometry record{
                        meshId, uint32_t(posVec.size()), uint32_t(mesh.indices.size()),
                        Protocol::GeometryFlags::Dynamic | Protocol::GeometryFlags::VertexUpdate |
                        (instance.deform ? Protocol::GeometryFlags::Deform : 0u), boneCount
                    };
                    RenderScene::MeshView source;
                    source.palette = RenderScene::Raw(*instance.palette);
                    if (!RenderScene::AppendGeometry(shared,bytes,record,source))
                    {
                        reject(Reason::Pose);
                        ++counts.poseDeferred;
                        // Never pair an old pose with the new transform. Leave this mesh out until it fits.
                        link.moreToSend = true;
                        continue;
                    }
                    known->second.lastPoseFrame = shared.Frame.FrameIndex;
                }
                uint32_t diffuseSlot = 0;
                uintptr_t diffuse = mesh.grcTexture;
                SignKey sign{};
                if (mesh.emissive && mesh.grcTexture && !mesh.IsSignal() && (index >= snapshot->instances.size() || mesh.buildingBone) &&
                    !instance.overrideTexture && !mesh.uvs.empty() && link.signs.size() < Protocol::MaxEmissiveDraws)
                {
                    const auto& m = instance.objectToWorld;
                    sign = MakeSignKey(Read<uintptr_t>(diffuse + 0x18), static_cast<uint32_t>(mesh.indices.size() / 3),
                        m[0][3], m[1][3], m[2][3]);
                    if (const auto current = SignTexture(sign, mesh.diffuseParameter, mesh.signMaterial))
                    {
                        diffuse = current;
                        sign.texture = Read<uintptr_t>(current + 0x18);
                    }
                }
                if (mesh.scriptDisplay && !mesh.uvs.empty())
                {
                    const auto header = DisplayHeader(mesh.diffuseParameter);
                    if (!header.d3d)
                    {
                        // Scripts can allocate the target after streaming in the prop.
                        if (!link.nextTextureRetry || link.nextTextureRetry > now+1000)
                            link.nextTextureRetry = now+1000;
                    }
                    else
                    {
                        const TextureKey key{mesh.diffuseParameter,header.d3d,0,false,true};
                        diffuseSlot = PublishTextureTier(key,header.width,header.height,Protocol::TextureTier::Close,
                            serial,now,decodeBudget,texBytes);
                        if (diffuseSlot && link.signs.size() < Protocol::MaxEmissiveDraws)
                        {
                            const auto& m = instance.objectToWorld;
                            sign = MakeSignKey(header.d3d,uint32_t(mesh.indices.size()/3),m[0][3],m[1][3],m[2][3]);
                        }
                    }
                }
                else if (!mesh.storefront && !mesh.uvs.empty())
                {
                    const bool lens = instance.lensGlass || (mesh.materialFlags & Protocol::InstanceFlags::VehicleLamp) != 0;
                    const bool detailed = lens || instance.detailedTexture || (mesh.cutout && !mesh.decal);
                    diffuseSlot = PublishTexture(instance.overrideTexture, detailed, serial, now, decodeBudget, texBytes, lens, instance.closeTexture);
                    if (!diffuseSlot && diffuse != instance.overrideTexture)
                        diffuseSlot = PublishTexture(diffuse, detailed, serial, now, decodeBudget, texBytes, lens, instance.closeTexture);
                }
                if (firstInstance)
                {
                    freeBytes -= requiredBytes;
                    if (known == link.meshCosts.end())
                        link.meshCosts.emplace(meshId, Connection::MeshCost{requiredBytes,shared.Frame.FrameIndex,now,nextGeneration});
                    else
                    {
                        if (isDynamic && newMesh) known->second.lastPoseFrame = shared.Frame.FrameIndex;
                        known->second.admitted = nextGeneration;
                    }
                }
                if (group) group->slots.push_back(instances);
                if (index < link.dynamicSlots.size()) link.dynamicSlots[index] = instances;
                auto& destination = shared.Instances[instances++];
                Protocol::Instance out{};
                out.Id = meshId;
                out.Contact = instance.part ? 0u : instance.contact;
                out.WaterZ = instance.waterZ;
                out.Owner = uint32_t(instance.owner) ^ (instance.part * 2654435761u);
                out.Flags = instance.flags | (instance.part ? Protocol::InstanceFlags::VehiclePart : 0u) |
                    (mesh.storefront ? Protocol::InstanceFlags::Storefront : 0u) |
                    (mesh.emissive ? Protocol::InstanceFlags::Emissive : 0u) |
                    (mesh.emissiveOnly ? Protocol::InstanceFlags::EmissiveOnly : 0u) |
                    (mesh.emissiveNight ? Protocol::InstanceFlags::EmissiveNight : 0u) |
                    mesh.materialFlags | (mesh.window ? Protocol::InstanceFlags::WindowPane : 0u) |
                    (mesh.ticker && !instance.overrideTexture ? Protocol::InstanceFlags::Ticker : 0u);
                if ((mesh.materialFlags & Protocol::InstanceFlags::VehicleLamp) && instance.owner &&
                    diffuseSlot && !mesh.colors.empty())
                {
                    // One dimmerSet belongs to the whole vehicle, including split lens meshes.
                    auto it = std::ranges::find(lampOwners, instance.owner, &LampOwner::entity);
                    const auto row = size_t(it - lampOwners.begin());
                    if (RenderScene::EmissionControl::Bind(out,uint32_t(row+1)) && it == lampOwners.end())
                        lampOwners.push_back({instance.owner, uint32_t(instances-1), instance.modelIndex});
                }
                out.AlbedoRgb8 = instance.colorRgb8 ? instance.colorRgb8 : mesh.albedoRgb8;
                if (hidePlayerHead && instance.playerHead) out.SetCameraVisible(false);
                out.SetSpecularWeightExponent(mesh.specularWeightExponent);
                if (mesh.emitterCover) out.SetEmitterCover(true);
                if (mesh.reflector) out.SetPlanarReflector(true);
                if (mesh.vertexTint) out.SetVertexTint(true);
                if (mesh.plate) out.SetCameraAlbedo(true);
                out.DiffuseTextureSlot = diffuseSlot;
                // Transition coverage and seed own the upper sixteen bits.
                out.Surface = instance.surfaceOverride & Protocol::SurfaceFlags::LodTransition ?
                    (mesh.surface & 0xffffu) | instance.surfaceOverride : mesh.surface | instance.surfaceOverride;
                const auto family=(out.Surface>>Protocol::SurfaceFlags::FamilyShift)&7u;
                if (family && family<=5 && !mesh.storefront && !mesh.decal && !mesh.emissive)
                {
                    namespace I=Protocol::InstanceFlags;
                    constexpr uint32_t families[]={0,I::Metal,I::Masonry,I::Fabric,I::Plastic,I::Road};
                    out.Flags=(out.Flags & ~(I::Metal|I::Masonry|I::Fabric|I::Plastic|I::Road)) | families[family];
                }
                Protocol::SetTintProperties(out);
                out.Tint = mesh.paintShader && (mesh.surface & Protocol::SurfaceFlags::Tint) ?
                    instance.colorRgb8 : mesh.tint;
                out.Layers = out.Damage = 0;
                if ((out.Flags & Protocol::InstanceFlags::Ped) && diffuseSlot && mesh.damageTexture &&
                    (mesh.surface & Protocol::SurfaceFlags::DamageWeights) && damageOwners.size() < 64)
                {
                    const auto texture = Read<uintptr_t>(mesh.damageTexture + 0x18);
                    if (texture && (out.Damage = PublishTexture(mesh.damageTexture,false,serial,now,decodeBudget,texBytes)))
                    {
                        damageOwners.push_back({uint32_t(instances-1),uint32_t(mesh.indices.size()/3),texture,instance.modelIndex});
                        damageTriangleBuckets[damageOwners.back().triangles & 4095u] = true;
                        out.Damage |= uint32_t(damageOwners.size()) << 16;
                    }
                }
                if ((out.Flags & Protocol::InstanceFlags::Vehicle) && !mesh.emissive && diffuseSlot)
                {
                    if ((mesh.surface & Protocol::SurfaceFlags::Livery) && mesh.liveryTexture)
                        out.Layers = PublishTexture(mesh.liveryTexture,instance.detailedTexture,serial,now,decodeBudget,texBytes,false,instance.closeTexture) << 16;
                    if ((out.Flags >> 24) && mesh.dirtTexture && !(mesh.surface & Protocol::SurfaceFlags::Interior))
                        out.Layers |= PublishTexture(mesh.dirtTexture,instance.detailedTexture,serial,now,decodeBudget,texBytes,false,instance.closeTexture);
                }
                if (mesh.window && diffuseSlot && index >= snapshot->instances.size())
                    link.windowSlots[mesh.id] = diffuseSlot;
                out.MaterialSlots = mesh.IsSignal() ? SignalGroup(instance) : 0u;
                if (mesh.signalDisc) out.MaterialSlots |= Protocol::SolidEmission;
                out.MaterialSlots |= mesh.additiveBlend;
                if (diffuseSlot && sign.texture)
                {
                    if (mesh.scriptDisplay)
                    {
                        DisplayBinding binding{sign,instance.modelIndex,link.signs.size(),TextureWrites::Revision(sign.texture),{}};
                        if (auto old = std::ranges::find(previousDisplays,sign,&DisplayBinding::key);
                            old != previousDisplays.end() && old->model == binding.model)
                            binding.visibility = old->visibility;
                        binding.publishedHidden = binding.visibility.Hidden();
                        if (!binding.publishedHidden)
                        {
                            // Native C1 writes lit video albedo and depth. C0
                            // adds the authored glow over that same surface.
                            // The solid layer hides the damaged backing even
                            // for black frames. Glass remains a separate pane.
                            out.Flags &= ~Protocol::InstanceFlags::EmissiveOnly;
                            out.MaterialSlots |= Protocol::Additive;
                        }
                        link.displays.push_back(binding);
                    }
                    link.signs.push_back({sign, mesh.diffuseParameter, mesh.signMaterial, instance.signTrack, mesh.scriptDisplay});
                    out.MaterialSlots |= static_cast<uint32_t>(link.signs.size()) << 16;
                }
                if (diffuseSlot && !mesh.emissive && instance.detailedTexture)
                {
                    if (allowNormals && mesh.normalTexture)
                        out.MaterialSlots = PublishTexture(mesh.normalTexture, instance.detailedTexture, serial, now, decodeBudget, texBytes, false, instance.closeTexture);
                    if (mesh.specTexture)
                        out.MaterialSlots |= PublishTexture(mesh.specTexture, instance.detailedTexture, serial, now, decodeBudget, texBytes, false, instance.closeTexture) << 16;
                }
                if (audit)
                {
                    counts.dynamic += isDynamic;
                    counts.uv += !mesh.uvs.empty();
                    counts.secondUV += (mesh.surface & Protocol::SurfaceFlags::SecondUV) != 0;
                    if (!mesh.storefront && !mesh.decal && !mesh.emissive)
                    {
                        if (isDynamic)
                        {
                            if (instance.deform)
                            {
                                ++counts.dented;
                                counts.dentNormals += hasNormals;
                            }
                            else
                            {
                                ++counts.skinned;
                                counts.skinNormals += hasNormals;
                            }
                            counts.posedMaps += mesh.normalTexture && (out.MaterialSlots & 65535u);
                        }
                        ++counts.eligible;
                        if (hasNormals) ++counts.smooth;
                        else if (mesh.normalType < counts.fallbackTypes.size()) ++counts.fallbackTypes[mesh.normalType];
                        else ++counts.noNormal;
                    }
                    if (!mesh.storefront && !mesh.uvs.empty() && (diffuse || instance.overrideTexture))
                    {
                        ++counts.diffuseRequested;
                        counts.diffuse += diffuseSlot != 0;
                    }
                    if (!mesh.emissive && mesh.normalTexture)
                    {
                        ++counts.normalSources;
                        counts.normalRequests += diffuseSlot && instance.detailedTexture && allowNormals;
                        counts.normal += (out.MaterialSlots & 65535u) != 0;
                    }
                    if (!mesh.emissive && mesh.specTexture)
                    {
                        ++counts.specSources;
                        counts.specRequests += diffuseSlot && instance.detailedTexture;
                        counts.spec += (out.MaterialSlots >> 16) != 0;
                    }
                }
                out.Reserved = mesh.emissive ? std::bit_cast<uint32_t>(mesh.emissiveMultiplier) : mesh.pbr;
                // The deferred facade shaders write half the weighted
                // intensity to G-buffer 2 R. Keep dull areas unchanged.
                if (mesh.maskedFinish && (out.Flags & Protocol::InstanceFlags::Building) &&
                    !mesh.decal && !mesh.reflector && !family &&
                    !(out.Flags & (Protocol::InstanceFlags::Metal | Protocol::InstanceFlags::Fabric |
                        Protocol::InstanceFlags::Road | Protocol::InstanceFlags::Plastic)))
                    out.SetMaskedFinish(0.50f,0.85f,0.50f,0.32f);
                if (mesh.reflector) out.Reserved = instance.reflectorOptics;
                if (out.Flags & Protocol::InstanceFlags::CarPaint)
                    Protocol::SetCoating(out,paintFinish,mesh.paintCoverage);
                if (mesh.printedSheet && diffuseSlot)
                    Protocol::SetPaneOptics(out,0.0001f,1.f,true);
                else if (out.Flags & Protocol::InstanceFlags::ThinGlass)
                    Protocol::SetPaneOptics(out,(out.Flags & Protocol::InstanceFlags::Vehicle) ? 0.005f : 0.012f,1.5f,
                        instance.lensGlass && diffuseSlot);
                std::memcpy(out.Transform, instance.objectToWorld, sizeof(out.Transform));
                // Membership can change for a single actor while most of the
                // acknowledged world remains byte-identical.
                if (std::memcmp(&destination,&out,sizeof(out))) destination = out;
            }
        // Old geometry stays pinned until the entire replacement is resident.
        // No game pointers are retained by the fallback.
        const uint32_t firstRetained = instances;
        const auto retained = link.placements.Commit(shared.Instances,instances,uint32_t(Protocol::MaxInstances),
            [&](const Protocol::Instance& old) {
                const auto it = link.meshCosts.find(old.Id);
                return it != link.meshCosts.end() && it->second.admitted >= link.fullGeneration;
            },
            [&](Protocol::Instance& old, const Sets::Set& set) {
                auto& cost = link.meshCosts.at(old.Id);
                cost.admitted = nextGeneration;
                cost.lastSeen = now;
                RenderScene::RefreshPlacement(old,set,shared.Instances,link.recycled);
            },
            [&](uint64_t id, const Sets::Set& set, bool kept) {
                if (audit)
                    FusionLog::Write("RayTracing","Coverage","serial %u set %llx ready slots %zu/%u reason %s retained %u\n",
                        serial,id,set.slots.size(),set.expected,Sets::Name(set.reason),unsigned(kept));
            });
        // Upload and pose deferrals already requested another full packet.
        // Clipping and invalid sources alone need new input to make progress.
        if (retained.awaiting || retained.kept) link.moreToSend = true;
        if (audit)
            FusionLog::Write("RayTracing","Coverage","serial %u sets waiting %u retained %u pinned meshes %u\n",
                serial,retained.pending,retained.kept,retained.pinned);
        if (sweepCaches)
            std::erase_if(link.meshCosts, [now](const auto& entry) { return now - entry.second.lastSeen > cacheSweepInterval; });
        PublishSigns(shared, snapshot.get());
        if (audit)
        {
            link.nextAudit = now + 3000;
            link.auditSerial = serial;
            link.auditSubmitted = instances;
            FusionLog::Write("RayTracing", "Coverage", "serial %u, submitted %u/%zu, world clipped before snapshot %zu, BLAS budget %u, queued %u, pose deferred %u, oversized %u, invalid %u\n",
                serial, instances, snapshot->Size(), snapshot->world ? snapshot->world->size()-snapshot->worldCount : 0,
                skippedByBudget, counts.deferred, counts.poseDeferred, counts.oversized, counts.invalid);
            FusionLog::Write("RayTracing", "Coverage", "serial %u, dynamic %u, UV0 %u, UV1 %u, smooth %u/%u, no NORMAL0 %u, diffuse %u/%u, map bound/requested/source normal %u/%u/%u, specular %u/%u/%u\n",
                serial, counts.dynamic, counts.uv, counts.secondUV, counts.smooth, counts.eligible, counts.noNormal,
                counts.diffuse, counts.diffuseRequested,
                counts.normal, counts.normalRequests, counts.normalSources, counts.spec, counts.specRequests, counts.specSources);
            FusionLog::Write("RayTracing", "Coverage", "serial %u, smooth skinned %u/%u, dented %u/%u, dynamic normal maps %u\n",
                serial, counts.skinNormals, counts.skinned, counts.dentNormals, counts.dented, counts.posedMaps);
            for (size_t type = 0; type < counts.fallbackTypes.size(); ++type)
                if (counts.fallbackTypes[type])
                    FusionLog::Write("RayTracing", "Coverage", "serial %u, NORMAL0 type %zu, geometric fallback %u\n",
                        serial, type, counts.fallbackTypes[type]);
        }
        shared.InstanceCount = instances;
        shared.MotionOnly = 0;
        shared.DynamicCount = static_cast<uint32_t>(std::ranges::count_if(link.dynamicSlots,
            [](uint32_t slot) { return slot != UINT32_MAX; }));
        if (instances > firstRetained)
        {
            // Keep moving fallbacks out of the static cache. All indexed actor
            // slots precede the insertion point and remain stable.
            auto* start = shared.Instances + firstRetained;
            auto* end = std::partition(start,shared.Instances+instances,[](const Protocol::Instance& item) {
                return (item.Flags & (Protocol::InstanceFlags::Ped | Protocol::InstanceFlags::Vehicle)) != 0;
            });
            std::rotate(shared.Instances+shared.DynamicCount,start,end);
            shared.DynamicCount += uint32_t(end-start);
        }
        shared.SkippedByBudget = skippedByBudget;
        const uint32_t bbCount = (std::min)(shared.BillboardCount, Protocol::MaxBillboards);
        for (uint32_t bi = 0; bi < bbCount; ++bi)
        {
            // Full packets can recycle old slots. Resolve even cached assignments again.
            if (!pendingBillboardTex[bi].d3d) continue;
            const auto& pt = pendingBillboardTex[bi];
            if (pt.width < 8 || pt.height < 8) continue;
            const TextureKey bkey{ 0, pt.d3d, 0, false };
            shared.Billboards[bi].TextureSlot = PublishTextureTier(
                bkey, pt.width, pt.height, Protocol::TextureTier::Standard, serial, now, decodeBudget, texBytes);
        }
        shared.GeometryBytes = static_cast<uint32_t>(bytes);
        shared.TextureBytes = static_cast<uint32_t>(texBytes);
        uint32_t textureCount = 0;
        for (auto& tier : link.textures)
        {
            tier.lastFull = serial;
            textureCount += static_cast<uint32_t>(tier.slots.size());
        }
        shared.Serial = serial;
        link.paintFinish = paintFinish;
        link.hidePlayerHead = hidePlayerHead;
        link.sent = std::move(snapshot);
        link.fullGeneration = nextGeneration;
        reportedTextureCount.store(textureCount, std::memory_order_relaxed);
        reportedTextureBytes.store(link.textureBytes, std::memory_order_relaxed);
    }

    struct SceneInit
    {
        SceneInit()
        {
            FusionFix::onBeforeReset() += []() { TargetReads::Reset(); atlasSampler.Reset(); rasterBound = 0; };
            FusionFix::onGameInitEvent() += []()
            {
                CIniReader ini("");
                ReadMaterialRules(ini);
                if (atlasMode)
                {
                    atlasSampler.pixels.resize(SurfaceAtlas::Bytes / 4);
                    for (unsigned i = 0; i < SurfaceAtlas::Count; ++i)
                        SurfaceAtlas::Generate(i, atlasSampler.pixels.data() + i * SurfaceAtlas::SliceWords);
                    CRenderPhaseDeferredLighting_SceneToGBuffer::OnAfterBuildRenderList() += []()
                    {
                        auto* cb = new T_CB_Generic_NoArgs([]() { atlasSampler.EndPass(); });
                        if (cb) cb->Append();
                    };
                }
                if (atlasMode || std::ranges::any_of(materialRules, [](const auto& item) { return item.second.pbr != 0; }))
                {
                    EntityClass::AddDrawHooks(BeginRasterModel, EndRasterModel);
                    DrawCapture::AddObserver(&ObserveRasterMaterial);
                }
                ReadSceneRules(ini);
                IniReload::Add(ReadSceneRules);
                debugSceneLog = ini.ReadInteger("DEBUG", "RayTracingSceneLog", 0) != 0;
                const int normals = ini.ReadInteger("DEBUG", "RayTracingVertexNormals", 1);
                vertexNormals = normals != 0;
                dynamicNormals = normals == 1;
                const auto readBuildingSetting = [](CIniReader& reader)
                {
                    const int explicitDebug = reader.ReadInteger("DEBUG", "RayTracingDebugView", -1);
                    if (explicitDebug >= 0)
                        debugView = uint32_t(std::clamp(explicitDebug, 0, int(Protocol::LastSceneView)));
                    else
                    {
                        const auto mode = static_cast<Protocol::RenderMode>(std::clamp(reader.ReadInteger("RAYTRACING", "RenderMode", 0), 0, 2));
                        const auto dbg = static_cast<Protocol::DebugView>(std::clamp(reader.ReadInteger("RAYTRACING", "DebugView", 0), 0, 6));
                        debugView = Protocol::ResolveView(mode, dbg);
                    }
                    recordFrames = uint32_t(std::clamp(reader.ReadInteger("DEBUG", "RayTracingRecordFrames", 0), 0, 600));
                    const bool independent = reader.ReadInteger("DEBUG", "RayTracingIndependentCamera", 0) != 0 ||
                        reader.ReadInteger("DEBUG", "RayTracingSkipRage3D", 0) != 0;
                    const bool hardware = independent && reader.ReadInteger("DEBUG","RayTracingHardwarePrimary",1) != 0;
                    disabledRaster = (hardware ? Protocol::RasterExperiment::RasterPrimary : 0u) |
                        (uint32_t(reader.ReadInteger("DEBUG", "RayTracingRasterDisable", 0)) & Protocol::RasterDisable::UserMask) |
                        ((uint32_t(reader.ReadInteger("DEBUG", "RayTracingRasterExperiments",
                            Protocol::CameraProfile::Standard >> Protocol::RasterExperiment::Shift)) <<
                            Protocol::RasterExperiment::Shift) & Protocol::RasterExperiment::Mask) |
                        (independent ? Protocol::RasterDisable::ScreenInputs : 0u);
                    disabledQuality = uint32_t(reader.ReadInteger("DEBUG", "RayTracingQualityDisable", 0));
                    disabledOptimizations = uint32_t(reader.ReadInteger("DEBUG", "RayTracingPerfDisable", 0)) & 2147483647u;
                    hybridBudgetMs = std::clamp(reader.ReadInteger("DEBUG","RayTracingHybridBudgetMs",20),0,100);
                    pathBudgetMs = std::clamp(reader.ReadInteger("DEBUG","RayTracingPathBudgetMs",24),0,100);
                    // The top comparison bit exceeds the signed INI reader's range.
                    const std::string mask = reader.ReadString("DEBUG","RayTracingCameraSampling","");
                    uint32_t sampling = Protocol::CameraSampling::Interactive;
                    const auto begin = mask.find_first_not_of(" \t");
                    if (begin != std::string::npos)
                    {
                        const char* first = mask.data()+begin;
                        const char* last = mask.data()+mask.size();
                        const bool hex = last-first>=2 && first[0]=='0' && (first[1]=='x' || first[1]=='X');
                        const auto parsed = std::from_chars(first+(hex ? 2 : 0),last,sampling,hex ? 16 : 10);
                        if (parsed.ec == std::errc::invalid_argument)
                            sampling = uint32_t(reader.ReadInteger("DEBUG","RayTracingCameraSampling",Protocol::CameraSampling::Interactive));
                    }
                    cameraSampling = sampling & Protocol::CameraSampling::Allowed;
                    profileRays = reader.ReadInteger("DEBUG", "RayTracingRayCounters", 0) != 0;
                    legacyFog = reader.ReadInteger("DEBUG", "RayTracingLegacyFog", 0) != 0;
                    traceBuildings.store(reader.ReadInteger("REFLECTIONS", "RayTracedReflectionsBuildings", 1) != 0,
                        std::memory_order_relaxed);
                };
                readBuildingSetting(ini);
                IniReload::Add(readBuildingSetting);
                const int configuredBudget = ini.ReadInteger("REFLECTIONS", "RayTracedReflectionsBlasBudget", 0);
                uint32_t chosenBudget = Protocol::DefaultBlasBudgetMiB;
                if (configuredBudget > 0)
                {
                    chosenBudget = static_cast<uint32_t>(std::clamp(configuredBudget,
                        int(Protocol::MinBlasBudgetMiB), int(Protocol::MaxBlasBudgetMiB)));
                }
                else
                {
                    // Query 64-bit DXGI_QUERY_VIDEO_MEMORY_INFO::Budget (safe in 32-bit processes where SIZE_T clamps at 4 GiB).
                    uint64_t bestVramBudget = 0;
                    if (HMODULE dxgi = LoadLibraryA("dxgi.dll"))
                    {
                        using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
                        if (auto createFactory = reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1")))
                        {
                            IDXGIFactory1* factory = nullptr;
                            if (SUCCEEDED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory)
                            {
                                IDXGIAdapter1* adapter1 = nullptr;
                                for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter1) != DXGI_ERROR_NOT_FOUND; ++ai)
                                {
                                    if (!adapter1) continue;
                                    DXGI_ADAPTER_DESC1 desc{};
                                    if (SUCCEEDED(adapter1->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                                    {
                                        IDXGIAdapter3* adapter3 = nullptr;
                                        if (SUCCEEDED(adapter1->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3)
                                        {
                                            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                                            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                                                bestVramBudget = (std::max)(bestVramBudget, info.Budget);
                                            adapter3->Release();
                                        }
                                    }
                                    adapter1->Release();
                                }
                                factory->Release();
                            }
                        }
                        FreeLibrary(dxgi);
                    }
                    const uint64_t vramMiB = bestVramBudget >> 20;
                    if (vramMiB >= 14000) chosenBudget = 1536;
                    else if (vramMiB >= 10000) chosenBudget = 1024;
                    else if (vramMiB >= 6500) chosenBudget = 768;
                    else if (vramMiB > 0) chosenBudget = 512;
                    FusionLog::Write("RayTracing", "Budget", "auto BLAS budget %u MiB (GPU local VRAM budget %llu MiB)\n",
                        chosenBudget, static_cast<unsigned long long>(vramMiB));
                }
                blasBudgetMiB.store(chosenBudget, std::memory_order_relaxed);
                const float configured = ini.ReadFloat("REFLECTIONS", "RayTracedReflectionsRadius",
                    ini.ReadFloat("DEBUG", "RayTracingSceneRadius", 200.0f));
                if (std::isfinite(configured))
                    activeRadius.store(std::clamp(configured, 25.0f, 600.0f));

                // RenderPed (CE 0xab7cb9): mov eax, [esi]; mov ecx, esi; call [eax+0x34]; push eax; call DwdStore::Get
                if (auto dwdCall = hook::pattern("8B 06 8B CE FF 50 34 50 E8 ? ? ? ? 8B 4C 24 28 8D 0C A9 83 C1 04"); dwdCall.size() == 1)
                {
                    const auto* site = dwdCall.get_first<uint8_t>(8);
                    const auto target = reinterpret_cast<uintptr_t>(site) + 5 + *reinterpret_cast<const int32_t*>(site + 1);
                    if (Read<uint8_t>(target) == 0x8B && Read<uint8_t>(target + 1) == 0x0D)
                        pDwdStoreGlobal = Read<uintptr_t>(target + 2);
                }

                // Match the native dot append, segment loop and batch draw before relying on CE locals.
                auto runs = hook::pattern("8B 4C 24 20 8B 54 24 44 8B 44 24 34 42 0F BE 80 A4 00 00 00 83 C1 10 89 54 24 44");
                if (runs.size() == 1)
                {
                    const auto site = runs.get_first<uint8_t>();
                    if (!std::memcmp(site - 0x6e, "\xe8\x13\x1f\x0e\x00", 5) &&
                        !std::memcmp(site + 0x4c, "\xe8\x19\x17\x0e\x00", 5))
                    {
                        static auto tickerHook = safetyhook::create_mid(site, ObserveTicker);
                        drawTickerBatch = injector::MakeCALL(site + 0x4c, DrawTickerWithHistory).get();
                        // CE 0xC85264 test eax,eax / je next board, after
                        // the sphere test and before the text lookup.
                        if (SceneCEBase() && tickerHook && drawTickerBatch &&
                            !std::memcmp(site - 0x6e2, "\x85\xc0\x0f\x84\x32\x07\x00\x00\x8a\x8e\xa5\x00\x00\x00", 14))
                        {
                            static auto visibility = safetyhook::create_mid(site - 0x6e2, SelectReflectedTicker);
                        }
                    }
                }
                if (const auto base = SceneCEBase())
                {
                    if (ini.ReadInteger("REFLECTIONS","RayTracingDistantTraffic",1))
                        DistantTraffic::Install(base);
                    constexpr uint32_t sites[] = {0x640AAA, 0x64100E, 0x64146F, 0x6417DF, 0x641DDA, 0x64230E};
                    static SafetyHookMid sirenHooks[std::size(sites)];
                    for (size_t i = 0; i < std::size(sites); ++i)
                    {
                        const auto site = base + sites[i];
                        if (Read<uint8_t>(site) == 0xE8 && site + 5 + Read<int32_t>(site + 1) == base + 0x81F020)
                            sirenHooks[i] = safetyhook::create_mid(reinterpret_cast<void*>(site), RecordSiren);
                    }
                    CoronaRender::pSirenIndices = &SelectSirens;
                    const auto cut=base+0x5ca7e0;
                    if (Read<uint32_t>(cut)==0x83ec8b55 && Read<uint8_t>(cut+6)==0xa1 &&
                        Read<uint8_t>(cut+0x2d3)==0xe8)
                    {
                        sectionArray=Read<uintptr_t>(cut+17);
                        sectionIndex=Read<uintptr_t>(cut+7);
                        static auto namedHook=safetyhook::create_mid(reinterpret_cast<void*>(cut+0x2d3),RecordCutLight);
                    }
                }
                RenderSkip::pWatchTextureWrites = []() { return reflectionsEnabled.load(std::memory_order_relaxed); };
                RenderSkip::pTextureWritten = &TextureWrites::Written;
                RenderSkip::pSpriteObserver = &ObserveSprites;
                if (ini.ReadInteger("REFLECTIONS","RayTracingParticleStreams",1))
                    RenderSkip::pBufferedSpriteObserver = &ObserveBufferedSprites;
                EntityClass::AddDrawHooks(BeginPlateModel, [](EntityClass::Kind) { activePlates = nullptr; });
                DrawCapture::AddObserver(&ObserveEmission);
                Upscaler::ObserveRayTracingLight = [](const rage::CLightSource& source, float spacing)
                {
                    if (!reflectionsEnabled.load(std::memory_order_relaxed))
                        return false;
                    const auto frame = FrameHistory::Frame();
                    if (drawnLightFrame != frame)
                    {
                        drawnLightFrame = frame;
                        headlightSpacing = spacing;
                        drawnLights.clear();
                    }
                    Protocol::Light light{};
                    if (drawnLights.size() < 1024 && ConvertLight(&source, light))
                    {
                        if ((source.mFlags & rage::LF_VEHICLE) && source.mRadius >= 8.0f && source.mProjTexHash)
                            light.HalfSpacing = spacing;
                        if (light.Flags & Protocol::LightFlags::Window)
                        {
                            light.Pad[1] = -1.f;
                            if (CanTraceContact(light, frame)) light.Flags |= Protocol::LightFlags::DxrContact;
                        }
                        drawnLights.push_back(light);
                    }
                    return (light.Flags & Protocol::LightFlags::DxrContact) != 0;
                };
                CRenderPhaseDeferredLighting_LightsToScreen::OnAfterBuildRenderList() += CaptureSubmittedLights;

                // Sample moving entities after physics and before the game builds the draw list.
                FusionFix::onAfterGameProcessEvent() += []()
                {
                    static uintptr_t lastPlayer = 0;
                    static uint32_t lastGameTime = 0;
                    if (!debugSceneLog && !reflectionsEnabled.load())
                    {
                        if (lastPlayer)
                            ResetCollectedScene();
                        lastPlayer = 0;
                        return;
                    }
                    const auto now = GetTickCount64();
                    if (now < nextCollection)
                        return;
                    nextCollection = now + CollectionInterval;
                    Placement place;
                    const auto player = FindPlayerPed ? reinterpret_cast<uintptr_t>(FindPlayerPed(0)) : 0;
                    if (!player || !GetPlacement(player, place))
                    {
                        if (lastPlayer)
                            ResetCollectedScene();
                        lastPlayer = 0;
                        return;
                    }
                    const float centre[] = { place.rows[0][3], place.rows[1][3], place.rows[2][3] };
                    const uint32_t gameTime = CTimer::m_snTimeInMilliseconds
                        ? static_cast<uint32_t>(*CTimer::m_snTimeInMilliseconds) : 0;
                    const Vector displacement{ centre[0] - lastCameraPos[0], centre[1] - lastCameraPos[1], centre[2] - lastCameraPos[2] };
                    constexpr float sceneJumpDistance = 100.0f;
                    if (lastPlayer && (lastPlayer != player || gameTime < lastGameTime ||
                        Dot(displacement, displacement) > sceneJumpDistance * sceneJumpDistance))
                        ResetCollectedScene();
                    lastPlayer = player;
                    lastGameTime = gameTime;
                    std::memcpy(lastCameraPos, centre, sizeof(centre));
                    static bool firstCollection = true;
                    if (firstCollection)
                        FusionLog::Write("Upscaler", "Scene", "First world collection, process %lu", GetCurrentProcessId());
                    SceneEditor();
                    Collect(now, centre, player);
                    if (firstCollection)
                    {
                        const auto scene = published.load();
                        FusionLog::Write("Upscaler", "Scene", "First collection finished in %llu ms, %zu instances",
                            GetTickCount64() - now, scene ? size_t(scene->Size()) : size_t(0));
                        firstCollection = false;
                    }
                };
                Upscaler::SetRayTracingScenePublisher(Publish, debugSceneLog);
                Upscaler::SetRayTracingFrame = [](const Protocol::FrameData& frame, float sceneRadius, bool waterGuide)
                {
                    currentFrame = frame;
                    // Snapshot once for both the bridge copy list and the scene packet.
                    currentRasterOptions = disabledRaster.load();
                    const auto camera = MakePriorityCamera(frame);
                    {
                        std::lock_guard lock(priorityCameraMutex);
                        priorityCamera = camera;
                    }
                    reflectionsEnabled.store((frame.Flags & Protocol::ReflectionFlags::Enabled) != 0 && !helperUnavailable.load());
                    const bool independentCam = Protocol::IndependentCamera(frame.Fx.Debug,currentRasterOptions);
                    // Independent cameras intersect sea level without a RAGE guide.
                    if (!independentCam && !waterGuide) currentFrame.Water = 0;
                    if (sceneRadius >= 25.0f && sceneRadius <= 2000.0f)
                        activeRadius.store(independentCam ? (std::max)(sceneRadius, 600.0f) : sceneRadius);
                    return independentCam;
                };
                Upscaler::IndependentCameraActive = []()
                {
                    return Protocol::IndependentCamera(Upscaler::RayReflectionView.load(),disabledRaster.load());
                };
                Upscaler::ReducedRasterReady = [](uint32_t frame, uint32_t view, uint32_t mask) -> bool
                {
                    const auto options = disabledRaster.load();
                    if ((options & mask) || (view != Protocol::ReducedRasterView && !Protocol::IndependentCamera(view,options)))
                        return false;
                    const auto* packet = link.shared;
                    return packet && helperReady.load() && reflectionsEnabled.load() &&
                        packet->Result == Protocol::Status::Ready && packet->FrameSerial &&
                        packet->RasterSerial == packet->FrameSerial && packet->Frame.Fx.Debug == view &&
                        packet->RasterDisabled == options && packet->Frame.FrameIndex + 1u == frame;
                };
                Upscaler::IsRayTracingReady = []() -> bool
                {
                    return reflectionsEnabled.load() && helperReady.load();
                };
            };
        }
    } init;
}

// Render thread only. Compare the submitted packet, including its admission budget, with
// the source snapshot. A placement match does not establish a ray hit on this triangle.
export void PublishRayCoronas(const float (*batch)[8], uint32_t count)
{
    std::lock_guard lock(coronaLock);
    coronaCount = (std::min)(count,96u);
    std::memcpy(coronas,batch,coronaCount * sizeof(coronas[0]));
    coronaTime = GetTickCount64();
}

export std::string InspectRayPlacement(uint16_t model, const float* position)
{
    if (!reflectionsEnabled.load() || !link.shared || !link.sent)
        return std::format("DXR packet unavailable, ticker replays {} lens replays {} signal replays {} siren batches {} glass replays {} decal replays {} effect replays {}", RenderSkip::tickerReplays, RenderSkip::lensReplays, RenderSkip::signalReplays, RenderSkip::sirenReplays, RenderSkip::glassReplays, RenderSkip::decalReplays, RenderSkip::effectReplays);
    const auto& packet = *link.shared;
    const auto& scene = *link.sent;
    std::unordered_set<uint64_t> meshes;
    auto nearOrigin = [&](const float (&m)[3][4]) {
        for (int i = 0; i < 3; ++i)
            if (!(std::abs(m[i][3] - position[i]) <= 0.05f)) return false;
        return true;
    };
    uint64_t displayMesh = 0;
    uint32_t displaySlot = 0;
    uint32_t plateReceivers = 0;
    uint32_t lensChannels = 0, atlasSlices = 0, atlasChannels = 0;
    for (size_t i = 0; i < scene.Size(); ++i)
    {
        const auto& inst = scene.At(i);
        if (inst.modelIndex != model || !nearOrigin(inst.objectToWorld)) continue;
        meshes.insert(inst.mesh->id);
        if (inst.mesh->scriptDisplay) displayMesh = inst.mesh->id;
        const auto slice = (inst.mesh->pbr >> 24) & 7u;
        if (slice && slice <= SurfaceAtlas::Count)
        {
            atlasSlices |= 1u << (slice-1);
            atlasChannels |= 1u << ((inst.mesh->pbr >> 27) & 3u);
        }
        if (inst.dynamicMeshId) meshes.insert(inst.dynamicMeshId);
        if (inst.mesh->materialFlags & RayTracingSceneProtocol::InstanceFlags::VehicleLamp)
            for (const auto color : inst.mesh->colors)
            {
                const auto channel = color >> 24;
                if (channel < 15) lensChannels |= 1u << channel;
            }
    }
    uint32_t matches = 0, flags = 0, missing = 0, refits = 0, lampRow = 0;
    std::string lensMaterials;
    uint32_t surfaces = 0, liveries = 0, dirtMasks = 0, damageMaps = 0, activeDamage = 0;
    for (size_t i = 0; !meshes.empty() && i < packet.InstanceCount && i < RayTracingSceneProtocol::MaxInstances; ++i)
    {
        const auto& inst = packet.Instances[i];
        if (meshes.contains(inst.Id) && nearOrigin(inst.Transform))
        {
            ++matches;
            if (displayMesh && inst.Id == displayMesh) displaySlot = inst.DiffuseTextureSlot;
            flags |= inst.Flags;
            if ((inst.Flags & RayTracingSceneProtocol::InstanceFlags::VehicleLamp) && (inst.Flags >> 24))
            {
                lampRow = inst.Flags >> 24;
                const auto gain = std::bit_cast<float>(inst.Reserved);
                lensMaterials += std::format(" tex {} gain {:.2f}", inst.DiffuseTextureSlot,
                    gain < 0 && lampRow <= std::size(packet.Frame.Fx.Dimmers) ? packet.Frame.Fx.Dimmers[lampRow - 1][15] : gain);
            }
            plateReceivers += inst.CameraAlbedo();
            surfaces |= inst.Surface;
            liveries += (inst.Layers >> 16) != 0;
            dirtMasks += (inst.Layers & 65535u) != 0;
            const auto row = inst.Damage >> 16;
            if (row && row <= 64)
            {
                ++damageMaps;
                activeDamage += std::ranges::any_of(packet.Frame.Fx.Damage[row-1],[](uint8_t v){ return v != 0; });
            }
            missing += inst.DiffuseTextureSlot == 0;
            refits += (inst.Flags & RayTracingSceneProtocol::InstanceFlags::Ped) && inst.Owner != 0;
        }
    }
    unsigned fades=0,cinematic=0;
    for (size_t i=0;i<packet.InstanceCount && i<RayTracingSceneProtocol::MaxInstances;++i)
    {
        const auto& inst=packet.Instances[i];
        fades+=(inst.Surface&RayTracingSceneProtocol::SurfaceFlags::LodTransition)!=0;
    }
    unsigned fallbackFills = 0, dxrContacts = 0, fills = 0, textured = 0, beams = 0, ownedBeams = 0;
    float nearestFill = 1e9f;
    for (uint32_t i = 0; i < packet.Frame.LightCount && i < RayTracingSceneProtocol::MaxLights; ++i)
    {
        const auto& light = packet.Frame.Lights[i];
        namespace L = RayTracingSceneProtocol::LightFlags;
        if ((light.Flags & (L::Spot | L::Vehicle | L::Fill)) == (L::Spot | L::Vehicle))
        {
            ++beams;
            if (light.Pad[0] != 0.f) ++ownedBeams;
        }
        if (light.Flags & L::Cinematic) ++cinematic;
        if (light.Flags & L::OutdoorFill) ++fallbackFills;
        if (light.Flags & L::DxrContact) ++dxrContacts;
        if (!(light.Flags & L::Window)) continue;
        ++fills;
        if (light.Pad[1] > 0.f) ++textured;
        float d2 = 0.f;
        for (int j = 0; j < 3; ++j)
        {
            const float d = packet.Frame.EyePosition[j] - light.Position[j];
            d2 += d*d;
        }
        nearestFill = (std::min)(nearestFill, d2);
    }
    unsigned emitters = 0;
    float nearest = 1e9f, gain = 0.f;
    for (const auto& pane : packet.Frame.Windows)
    {
        if (!pane.TextureSlot) break;
        ++emitters;
        float d2 = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            const float d = packet.Frame.EyePosition[i] - pane.Center[i];
            d2 += d*d;
        }
        if (d2 < nearest) { nearest = d2; gain = pane.Strength; }
    }
    std::string families;
    if (displayMesh)
    {
        families += std::format(" script_rt slot {} total video uploads {}",displaySlot,link.displayUploads);
        for (const auto& screen : link.displays)
        {
            const auto& key = screen.key;
            if (screen.model == model && MakeSignKey(key.texture,key.primitives,position[0],position[1],position[2]) == key)
                families += screen.visibility.Hidden() ? " hidden" : screen.visibility.confirmed ? " visible" : " unconfirmed";
        }
    }
    namespace I = RayTracingSceneProtocol::InstanceFlags;
    auto family = [&](uint32_t flag, const char* text) { if (flags & flag) families += text; };
    family(I::Foliage," leaf"); family(I::Grass," grass"); family(I::Hair," hair"); family(I::ThinGlass," glass");
    family(I::Fence," fence"); family(I::Metal," metal"); family(I::Masonry," masonry"); family(I::Fabric," cloth");
    family(I::Plastic," plastic"); family(I::Road," road"); family(I::Layer," decal"); family(I::CarPaint," paint");
    family(I::VehicleLamp," lamp"); family(I::Storefront," pane");
    if (atlasSlices & 1u) families += " atlas-asphalt";
    if (atlasSlices & 2u) families += " atlas-concrete";
    if (atlasSlices & 4u) families += " atlas-soil";
    if (atlasSlices & 8u) families += " atlas-brick";
    if (atlasChannels & 2u) families += " atlas-spec-R";
    if (atlasChannels & 4u) families += " atlas-spec-G";
    if (atlasChannels & 8u) families += " atlas-spec-B";
    if (lampRow && lampRow <= std::size(packet.Frame.Fx.Dimmers))
    {
        const auto& values = packet.Frame.Fx.Dimmers[lampRow - 1];
        families += std::format(" row {}{} lens channels", lampRow, lensMaterials);
        for (unsigned channel = 0; channel < 15; ++channel)
            if (lensChannels & (1u << channel))
                families += std::format(" {}={:.2f}", channel, values[channel]);
    }
    const auto& fx = packet.Frame.Fx;
    unsigned sirenCount = 0;
    for (size_t i = 0; i < fx.Particles && i < std::size(fx.ParticleShape); ++i)
        if (fx.ParticleShape[i][2] > 0) ++sirenCount;
    return std::format("source meshes {} missing diffuse {} ped parts {} families [{}] ",meshes.size(),missing,refits,families) +
        std::format("surface {:#x} liveries {} dirt masks {} active damage {}/{} scene captured sprites {}/{} ",
            surfaces,liveries,dirtMasks,activeDamage,damageMaps,capturedSpriteCount,packet.Frame.Fx.Particles) +
        std::format("siren quads {} transition meshes {} cinematic lights {} ",sirenCount,fades,cinematic) +
        std::format("plate receivers {} frame plate draws {} replays {} ",plateReceivers,
            plateFrame == FrameHistory::Frame() ? plateMatches : 0u,
            plateFrame == FrameHistory::Frame() ? RenderSkip::albedoReplays : 0u) +
        DistantTraffic::Report() +
        std::format("scene sync matched {} fallback {} ", matchedFrames, unmatchedFrames) +
        std::format("DXR packet {} frame {} ready {} placement matches {} flags {:#x} scene ticker runs {} dots {} "
        "scene window emitters {} nearest {:.2f} m gain {:.2f} matched window fills {} nearest {:.2f} m textured {} outdoor fallback {} owned beams {}/{} DXR contacts {} local pass {} ticker replays {} lens replays {} signal replays {} siren batches {} glass replays {} decal replays {} effect replays {}",
        packet.Serial, packet.FrameSerial, helperReady.load(), matches, flags, packet.Frame.Tickers.Count,
        packet.Frame.Tickers.Dots, emitters, emitters ? std::sqrt(nearest) : -1.f, gain,
        fills, fills ? std::sqrt(nearestFill) : -1.f, textured, fallbackFills, ownedBeams, beams,
        dxrContacts, packet.LocalShadowSerial, RenderSkip::tickerReplays, RenderSkip::lensReplays, RenderSkip::signalReplays, RenderSkip::sirenReplays, RenderSkip::glassReplays, RenderSkip::decalReplays, RenderSkip::effectReplays);
}

// Session-only lights, edited through the existing localhost debug server.
export void SetRayRecording(uint32_t frames)
{
    if (frames > 600u) throw std::runtime_error("expected 0 to 600 frames");
    if (frames && debugView.load() < RayTracingSceneProtocol::RasterView)
        throw std::runtime_error("activate a raster view before recording");
    if (frames && recordFrames.load()) throw std::runtime_error("send record 0 to rearm first");
    recordFrames.store(frames);
}

export void SetRayView(uint32_t mode)
{
    if (mode > RayTracingSceneProtocol::LastSceneView) throw std::runtime_error("invalid DXR view");
    debugView = mode;
}

export void EditRayLight(uint32_t slot, uint32_t shape, float x, float y, float z, float dx, float dy, float dz,
    float red, float green, float blue, float width, float height, float range)
{
    for (float v : {x,y,z,dx,dy,dz,red,green,blue,width,height,range})
        if (!std::isfinite(v) || std::abs(v) > 50000.f) throw std::runtime_error("invalid DXR light parameter");
    const float len = std::sqrt(dx*dx+dy*dy+dz*dz);
    if (slot >= 8 || shape > 3 || len < 0.001f || width <= 0 || height <= 0 || width > 25 || height > 25 ||
        range < 0.1f || range > 100 || (std::min)({red,green,blue}) < 0 || (std::max)({red,green,blue}) > 256)
        throw std::runtime_error("DXR light parameter out of range");
    std::lock_guard lock(editorMutex);
    editedLights[slot] = {{x,y,z},float(shape),{dx/len,dy/len,dz/len},width,{red,green,blue},height,range,{}};
    ++editSerial;
}
