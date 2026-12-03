#pragma once

#include <cstddef>
#include <cstdint>
#include <cwchar>

namespace RayTracingSceneProtocol
{
    constexpr uint32_t Magic = 0x46525432;
    constexpr size_t MaxInstances = 16384;
    constexpr size_t GeometryCapacity = 4u << 20;
    constexpr uint32_t MaxNewMeshes = 32;

    inline void MappingName(wchar_t (&name)[96], uint32_t process)
    {
        std::swprintf(name, 96, L"Local\\GTAIV.EFLC.FusionFix.DXR.%u", process);
    }

    // Geometry is model-space float3 positions followed by uint32 indices. Instances use D3D12's 3x4 transform.
    struct Geometry
    {
        uint64_t Id;
        uint32_t Vertices;
        uint32_t Indices;
    };
    struct Instance
    {
        uint64_t Id;
        float Transform[3][4];
    };
    enum class Status : uint32_t { Waiting, Ready, Unsupported, Failed };
    struct RejectedMesh
    {
        uint64_t Id;
        uint32_t RequiredBytes; // UINT32_MAX if the mesh cannot be built
        uint32_t Reserved;
    };

    // The existing upscaler request/response events synchronize the entire payload. The game publishes after
    // collecting the previous Evaluate, and the helper reads before answering the next one.
    struct Shared
    {
        uint32_t Signature;
        uint32_t Serial;
        uint32_t GeometryBytes;
        uint32_t InstanceCount;
        Status Result;
        uint32_t SeenSerial;
        uint32_t BuiltInstances;
        uint32_t ResidentMeshes;
        uint32_t FreeBottomBytes;
        uint32_t RejectedCount;
        RejectedMesh Rejected[MaxNewMeshes];
        Instance Instances[MaxInstances];
        uint8_t GeometryData[GeometryCapacity];
    };
    static_assert(sizeof(Geometry) == 16 && sizeof(Instance) == 56 && sizeof(RejectedMesh) == 16);
    static_assert(offsetof(Shared, Instances) == 552 && offsetof(Shared, GeometryData) == 552 + MaxInstances * sizeof(Instance));
}
