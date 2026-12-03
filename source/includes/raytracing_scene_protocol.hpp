#pragma once

#include <cstddef>
#include <cstdint>
#include <cwchar>

namespace RayTracingSceneProtocol
{
    constexpr uint32_t Magic = 0x46525431;
    constexpr size_t MaxInstances = 16384;
    constexpr size_t GeometryCapacity = 4u << 20;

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
        Instance Instances[MaxInstances];
        uint8_t GeometryData[GeometryCapacity];
    };
    static_assert(sizeof(Geometry) == 16 && sizeof(Instance) == 56);
    static_assert(offsetof(Shared, Instances) == 32 && offsetof(Shared, GeometryData) == 32 + MaxInstances * sizeof(Instance));
}
