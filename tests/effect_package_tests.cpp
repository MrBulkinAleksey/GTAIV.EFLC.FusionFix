#ifdef _WIN32
#include "check.hpp"
#include <Windows.h>
#include <d3d9.h>
#include "resources/temporal/TemporalIds.h"
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

// Inspect the SM3 resources actually loaded by the motion pass. Instruction
// lengths exclude the opcode token. Skip comments, including the constant table.
static bool CameraMotionOutputs(HMODULE plugin, int id, DWORD expected)
{
    auto info = FindResourceW(plugin, MAKEINTRESOURCEW(id), RT_RCDATA);
    auto loaded = info ? LoadResource(plugin, info) : nullptr;
    auto bytes = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = bytes ? SizeofResource(plugin, info) : 0;
    if (!size || size % sizeof(DWORD)) return false;
    std::vector<DWORD> shader(size / sizeof(DWORD));
    std::memcpy(shader.data(), bytes, size);
    if (shader[0] != D3DPS_VERSION(3, 0)) return false;

    DWORD writes[4]{}, outputs = 0, samples = 0;
    for (size_t i = 1; i < shader.size();)
    {
        const DWORD token = shader[i++];
        const DWORD op = token & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END)
        {
            constexpr DWORD motion = D3DSP_WRITEMASK_0 | D3DSP_WRITEMASK_1;
            return outputs == expected && samples == 1 && (writes[0] & motion) == motion &&
                (writes[1] & D3DSP_WRITEMASK_0) && (!(expected & 4u) || (writes[2] & D3DSP_WRITEMASK_0));
        }
        const DWORD count = op == D3DSIO_COMMENT
            ? (token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT
            : (token & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (count > shader.size() - i) return false;
        if (op == D3DSIO_TEX || op == D3DSIO_TEXLDD || op == D3DSIO_TEXLDL) ++samples;
        if (op != D3DSIO_COMMENT && op != D3DSIO_DCL && count)
        {
            const DWORD dst = shader[i];
            const DWORD type = ((dst & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
                               ((dst & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
            if (type == D3DSPR_COLOROUT)
            {
                const DWORD slot = dst & D3DSP_REGNUM_MASK;
                if (slot >= 4) return false;
                outputs |= 1u << slot;
                writes[slot] |= dst & D3DSP_WRITEMASK_ALL;
            }
        }
        i += count;
    }
    return false;
}

TEST(packaged_effects_match_their_source_and_default_bytecode)
{
    // CI provides the built ASI. Logic-only test builds need no game files.
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"FUSIONFIX_TEST_ASI", path, MAX_PATH);
    if (!length) return;
    CHECK(length < MAX_PATH);
    if (length >= MAX_PATH) return;
    const auto plugin = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    CHECK(plugin != nullptr);
    if (!plugin) return;

    struct Effect { int id; const char* name; };
    static constexpr Effect effects[] = {
        {133, "AO"}, {136, "SSR"}, {138, "Clouds"}, {139, "WetGround"},
        {140, "HeadlightGlints"}, {141, "HiZ"}, {142, "SkyAtmosphere"},
        {143, "GpuGrass"}, {144, "WaterFarLayer"}
    };
    for (const auto& effect : effects)
    {
        auto matches = [&](LPCWSTR type, const char* extension)
        {
            const auto file = std::string("source/resources/") + effect.name + extension;
            std::ifstream input(file, std::ios::binary);
            const std::string expected{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            const auto info = FindResourceW(plugin, MAKEINTRESOURCEW(effect.id), type);
            const auto loaded = info ? LoadResource(plugin, info) : nullptr;
            const auto bytes = loaded ? LockResource(loaded) : nullptr;
            if (bytes && !expected.empty() && SizeofResource(plugin, info) == expected.size() &&
                std::memcmp(bytes, expected.data(), expected.size()) == 0) return true;
            std::printf("Missing or stale resource %d (%s)\n", effect.id, file.c_str());
            return false;
        };
        CHECK(matches(RT_RCDATA, ".fx"));
        CHECK(matches(L"FXO", ".fxo"));
    }
    CHECK(CameraMotionOutputs(plugin, IDR_TEMPORAL_PS_CAMERA, 0b011));
    CHECK(CameraMotionOutputs(plugin, IDR_TEMPORAL_PS_CAMERA_DEPTH, 0b111));
    FreeLibrary(plugin);
}
#endif
