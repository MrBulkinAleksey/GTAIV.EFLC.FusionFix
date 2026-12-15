#pragma once

#include <cwchar>
#include "renderer/scene.hpp"

// GTA IV shared-memory transport. Other producers submit RenderScene::Packet directly.
namespace RayTracingSceneProtocol
{
    using namespace RenderScene;
    using Shared = RenderScene::Packet;

    inline void MappingName(wchar_t (&name)[96], uint32_t process)
    {
        std::swprintf(name, 96, L"Local\\GTAIV.EFLC.FusionFix.DXR.%u.%u", process, Version);
    }
}
