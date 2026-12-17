#pragma once

#include <windows.h>
#include "raytracing_scene_protocol.hpp"

namespace GtaIV
{
    inline void UpgradeArchive(RenderScene::Packet& p, uint32_t updatedInstances)
    {
        namespace Adapter = RayTracingSceneProtocol;
        // Through protocol 45 this word held two bits per traffic group.
        Adapter::SetMaterialInputs(p.Frame,p.Frame.EmissionBandCount);
        for (uint32_t i=0; i<p.Frame.LightCount; ++i) Adapter::SetLightProperties(p.Frame.Lights[i]);
        for (uint32_t i=0; i<updatedInstances; ++i) Adapter::SetTintProperties(p.Instances[i]);
    }

    class SceneSource
    {
        HANDLE mapping = nullptr;
        RenderScene::Packet* packet = nullptr;

    public:
        SceneSource() = default;
        SceneSource(const SceneSource&) = delete;
        SceneSource& operator=(const SceneSource&) = delete;
        ~SceneSource() { Reset(); }

        void Reset()
        {
            if (packet) UnmapViewOfFile(packet);
            if (mapping) CloseHandle(mapping);
            packet = nullptr;
            mapping = nullptr;
        }

        RenderScene::Packet* Acquire(uint32_t process)
        {
            if (packet) return packet;
            wchar_t name[96];
            RayTracingSceneProtocol::MappingName(name,process);
            mapping = OpenFileMappingW(FILE_MAP_WRITE,FALSE,name);
            if (!mapping) return nullptr;
            packet = static_cast<RenderScene::Packet*>(MapViewOfFile(mapping,FILE_MAP_WRITE,0,0,sizeof(*packet)));
            if (!packet) Reset();
            return packet;
        }
    };
}
