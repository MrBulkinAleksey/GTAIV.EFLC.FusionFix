#ifdef _WIN32
#include "check.hpp"
#include <Windows.h>
#include <d3d9.h>
#include "resources/temporal/TemporalIds.h"
#include "resources/CASIds.h"
#include "resources/SMAAIds.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

// Read the SM3 resources used by the game. Count static texture instructions
// per sampler, including those guarded by runtime branches.
static bool PixelPass(HMODULE plugin, int id, std::initializer_list<DWORD> channels,
    std::initializer_list<DWORD> reads, bool allowPower = true)
{
    auto info = FindResourceW(plugin, MAKEINTRESOURCEW(id), RT_RCDATA);
    auto loaded = info ? LoadResource(plugin, info) : nullptr;
    auto bytes = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = bytes ? SizeofResource(plugin, info) : 0;
    if (!size || size % sizeof(DWORD)) return false;
    std::vector<DWORD> shader(size / sizeof(DWORD));
    std::memcpy(shader.data(), bytes, size);
    if (shader[0] != D3DPS_VERSION(3, 0)) return false;

    DWORD writes[4]{}, samples[16]{};
    if (channels.size() > 4 || reads.size() > 16) return false;
    auto registerType = [](DWORD token)
    {
        return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
               ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
    };
    for (size_t i = 1; i < shader.size();)
    {
        const DWORD token = shader[i++];
        const DWORD op = token & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END)
        {
            for (size_t slot = 0; slot < 4; ++slot)
            {
                const DWORD mask = slot < channels.size() ? channels.begin()[slot] : 0;
                if (mask ? (writes[slot] & mask) != mask : writes[slot] != 0) return false;
            }
            if (!reads.size()) return true;
            bool matched = true;
            for (size_t slot = 0; slot < 16; ++slot)
            {
                const DWORD expected = slot < reads.size() ? reads.begin()[slot] : 0;
                if (samples[slot] == expected) continue;
                std::printf("Pixel shader resource %d sampler s%zu expected %lu texture instructions, got %lu\n",
                    id, slot, expected, samples[slot]);
                matched = false;
            }
            return matched;
        }
        const DWORD count = op == D3DSIO_COMMENT
            ? (token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT
            : (token & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (count > shader.size() - i) return false;
        // These full-screen passes must overwrite their destinations without a clear.
        if (op == D3DSIO_TEXKILL) return false;
        // A runtime HDR check can leave a log/exp pair for every SDR channel.
        if (!allowPower && (op == D3DSIO_POW || op == D3DSIO_LOG || op == D3DSIO_EXP)) return false;
        if (op == D3DSIO_TEX || op == D3DSIO_TEXLDD || op == D3DSIO_TEXLDL)
        {
            // Destination, coordinates, sampler, then optional gradients.
            if (count < 3 || registerType(shader[i + 2]) != D3DSPR_SAMPLER) return false;
            const DWORD sampler = shader[i + 2] & D3DSP_REGNUM_MASK;
            if (sampler >= 16) return false;
            ++samples[sampler];
        }
        if (op != D3DSIO_COMMENT && op != D3DSIO_DCL && count)
        {
            const DWORD dst = shader[i];
            if (registerType(dst) == D3DSPR_COLOROUT)
            {
                const DWORD slot = dst & D3DSP_REGNUM_MASK;
                if (slot >= 4) return false;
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
    constexpr DWORD red = D3DSP_WRITEMASK_0;
    constexpr DWORD rg = red | D3DSP_WRITEMASK_1;
    constexpr DWORD rgb = rg | D3DSP_WRITEMASK_2;
    // The SMAA search loop varies across presets. Only require all four weights and no discard.
    CHECK(PixelPass(plugin, IDR_SMAA_BlendingWeightsCalculation_compiled, {D3DSP_WRITEMASK_ALL}, {}));
    CHECK(PixelPass(plugin, IDR_CAS_PS_compiled, {rgb}, {0, 0, 9}, false));
    CHECK(PixelPass(plugin, IDR_CASMasked_PS_compiled, {rgb}, {0, 0, 9, 9, 9}));
    CHECK(PixelPass(plugin, IDR_CASRendered_PS_compiled, {rgb}, {0, 0, 9, 0, 9}));
    CHECK(PixelPass(plugin, IDR_CASMaskedSDR_PS_compiled, {rgb}, {0, 0, 9, 9, 9}, false));
    CHECK(PixelPass(plugin, IDR_CASRenderedSDR_PS_compiled, {rgb}, {0, 0, 9, 0, 9}, false));
    CHECK(PixelPass(plugin, IDR_CASUnmasked_PS_compiled, {rgb}, {0, 0, 9}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_CAMERA, {rg, red}, {1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_CAMERA_DEPTH, {rg, red, red}, {1}));
    // HistoryMotion reads s2 at the current pixel and conditionally at a foreground neighbour.
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_RESOLVE, {rgb, rgb}, {9, 5, 2, 9, 1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_IN_PLACE, {rgb}, {9, 5, 2, 9, 1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_STEADY_DEPTH, {red}, {9, 1, 2}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_OPAQUE_LUMA, {red}, {1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_REACTIVE, {red}, {1, 1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_RAIN_LAYER, {rgb}, {1, 1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_RAIN_COMPOSITE, {rgb}, {1}));
    FreeLibrary(plugin);
}
#endif
