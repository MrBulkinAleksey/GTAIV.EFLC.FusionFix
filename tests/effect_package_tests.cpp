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
#include <string_view>

static DWORD RegisterType(DWORD token)
{
    return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
           ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

static DWORD OperandCount(DWORD token)
{
    return (token & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT
        ? (token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT
        : (token & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
}

// FXC can select the wrong sign when a fastopt loop limit shares a
// constant with another expression. Match only a scalar mov immediately
// consumed as the upper bound of a break_ge, including the register lane.
struct MarchBounds
{
    const DWORD* definitions[224]{};
    const DWORD* move = nullptr;
    unsigned checked = 0;

    bool Observe(DWORD instruction, const DWORD* args, DWORD count)
    {
        const auto opcode = instruction & D3DSI_OPCODE_MASK;
        const auto* previous = move;
        move = nullptr;
        if (opcode == D3DSIO_DEF && count == 5 && RegisterType(args[0]) == D3DSPR_CONST)
        {
            const DWORD index = args[0] & D3DSP_REGNUM_MASK;
            if (index < std::size(definitions)) definitions[index] = args + 1;
        }
        if (opcode == D3DSIO_MOV && count == 2 && RegisterType(args[0]) == D3DSPR_TEMP &&
            RegisterType(args[1]) == D3DSPR_CONST)
            move = args;

        // SM3 comparison control 3 is GE. The right operand must be
        // exactly the value written by the preceding instruction.
        if (!previous || opcode != D3DSIO_BREAKC || count != 2 || ((instruction >> 16) & 7) != 3)
            return true;
        const DWORD reg = args[1];
        const DWORD lane = (reg >> 16) & 3;
        if (RegisterType(reg) != D3DSPR_TEMP || (reg & D3DSP_SRCMOD_MASK) ||
            (reg & D3DSP_REGNUM_MASK) != (previous[0] & D3DSP_REGNUM_MASK) ||
            (previous[0] & D3DSP_WRITEMASK_ALL) != (D3DSP_WRITEMASK_0 << lane))
            return true;

        const DWORD source = previous[1], index = source & D3DSP_REGNUM_MASK;
        const DWORD modifier = source & D3DSP_SRCMOD_MASK;
        if (index >= std::size(definitions) || !definitions[index] ||
            (modifier != D3DSPSM_NONE && modifier != D3DSPSM_NEG)) return true;
        const DWORD component = (source >> (16 + 2 * lane)) & 3;
        float value;
        std::memcpy(&value, definitions[index] + component, sizeof(value));
        ++checked;
        return (modifier == D3DSPSM_NEG ? -value : value) > 0.f;
    }
};

static bool CountTextureRead(DWORD op, const DWORD* args, DWORD count, DWORD (&samples)[16])
{
    if (op != D3DSIO_TEX && op != D3DSIO_TEXLDD && op != D3DSIO_TEXLDL) return true;
    // Destination, coordinates, sampler, then optional gradients.
    if (count < 3 || RegisterType(args[2]) != D3DSPR_SAMPLER) return false;
    const DWORD sampler = args[2] & D3DSP_REGNUM_MASK;
    if (sampler >= 16) return false;
    ++samples[sampler];
    return true;
}

// CTAB offsets are relative to the header after the four-character tag.
// FXC assigns different sampler slots to the water and opaque traces.
static DWORD SamplerSlot(const DWORD* comment, DWORD count, std::string_view target)
{
    if (count < 8 || comment[0] != MAKEFOURCC('C','T','A','B')) return 16;
    const auto* header = comment + 1;
    const std::string_view bytes(reinterpret_cast<const char*>(header), (count - 1) * sizeof(DWORD));
    const DWORD entries = header[3], offset = header[4];
    if (offset % 4 || offset > bytes.size() || entries > (bytes.size() - offset) / 20) return 16;
    for (DWORD i = 0; i < entries; ++i)
    {
        const auto* entry = header + offset / 4 + 5 * i;
        if (entry[0] < bytes.size() && target.size() < bytes.size() - entry[0] &&
            bytes[entry[0] + target.size()] == 0 && bytes.substr(entry[0], target.size()) == target)
            return entry[1] >> 16;
    }
    return 16;
}

static bool CheckEffectShaders(const std::string& effect, const char* name)
{
    if (effect.empty() || effect.size() % sizeof(DWORD)) return false;
    std::vector<DWORD> words(effect.size() / sizeof(DWORD));
    std::memcpy(words.data(), effect.data(), effect.size());
    unsigned checked = 0;
    unsigned skinFilters = 0, gtaoPasses = 0, blurPasses = 0, waterPasses = 0;
    bool neighbourFill = false, spreadFill = false;
    bool generalFilter = false, unitFilter = false, fullUnitFilter = false, fullTwoFilter = false;
    for (size_t start = 0; start + 2 < words.size(); ++start)
    {
        // The CTAB comment contains a second copy of the shader version.
        if (words[start] != D3DPS_VERSION(3, 0) || (words[start + 1] & D3DSI_OPCODE_MASK) != D3DSIO_COMMENT)
            continue;
        MarchBounds bounds;
        DWORD samples[16]{};
        bool denoise = false, skin = false, gtao = false;
        bool blur = false, water = false;
        DWORD historySlot = 16, surfaceSlot = 16;
        unsigned surfaceTaps = 0;
        unsigned nesting = 0, centreDepth = 0, blurTaps = 0;
        unsigned branches = 0, rotations = 0;
        bool neighbours = false, spread = false;
        DWORD repeatCounts[16]{};
        bool fillLoop = false;
        unsigned cmpRun = 0, longestRun = 0;
        size_t i = start + 1;
        for (;;)
        {
            if (i == words.size()) return false;
            const DWORD token = words[i++];
            if ((token & D3DSI_OPCODE_MASK) == D3DSIO_END) break;
            const DWORD count = OperandCount(token);
            if (count > words.size() - i) return false;
            const DWORD op = token & D3DSI_OPCODE_MASK;
            // A PRES comment also contains names such as vec4WaterRings
            // and fNeighbourFill, sometimes for a different pass. Only the
            // pixel shader's own CTAB describes its bound samplers.
            if (op == D3DSIO_COMMENT && count && words[i] == MAKEFOURCC('C','T','A','B'))
            {
                const std::string_view table(effect.data() + i * sizeof(DWORD), count * sizeof(DWORD));
                denoise |= table.find("fDenoiseSSROnly") != std::string_view::npos;
                skin |= table.find("vec4SkinStep") != std::string_view::npos;
                gtao |= table.find("fGTAOStrength") != std::string_view::npos;
                neighbours |= table.find("fNeighbourFill") != std::string_view::npos;
                spread |= table.find("fSpreadRadius") != std::string_view::npos;
                if (table.find("fReflectionBlur") != std::string_view::npos ||
                    table.find("fWaterBlur") != std::string_view::npos)
                {
                    blur = true;
                    historySlot = SamplerSlot(words.data() + i, count, "HistoryTex");
                    if (historySlot >= 16)
                    {
                        std::printf("%s missing HistoryTex at byte %zu\n", name, start * sizeof(DWORD));
                        return false;
                    }
                }
                if (table.find("vec4WaterRings") != std::string_view::npos)
                {
                    water = true;
                    surfaceSlot = SamplerSlot(words.data() + i, count, "SurfaceTex");
                    if (surfaceSlot >= 16)
                    {
                        std::printf("%s missing SurfaceTex at byte %zu\n", name, start * sizeof(DWORD));
                        return false;
                    }
                }
            }
            if (op == D3DSIO_SINCOS) ++rotations;
            if (neighbours || spread)
            {
                // FXC emits fixed REP counts for the rotating fill rings.
                // The fallback shader also has unrelated 4 and 255 loops.
                if ((op == D3DSIO_DEFI || op == D3DSIO_REP) && count &&
                    RegisterType(words[i]) == D3DSPR_CONSTINT)
                {
                    const DWORD index = words[i] & D3DSP_REGNUM_MASK;
                    if (index >= std::size(repeatCounts)) return false;
                    if (op == D3DSIO_DEFI && count == 5) repeatCounts[index] = words[i + 1];
                    if (op == D3DSIO_REP && count == 1)
                        fillLoop |= repeatCounts[index] == (spread ? 8u : 12u);
                }
                cmpRun = op == D3DSIO_CMP ? cmpRun + 1 : 0;
                if (cmpRun > longestRun) longestRun = cmpRun;
            }
            if (skin && (op == D3DSIO_IF || op == D3DSIO_IFC)) ++branches;
            if (op == D3DSIO_IF || op == D3DSIO_IFC) ++nesting;
            if (op == D3DSIO_ENDIF && nesting) --nesting;
            if ((denoise || skin || blur || water) && !CountTextureRead(op, words.data() + i, count, samples)) return false;
            if (water && nesting && op == D3DSIO_TEXLDL && (words[i + 2] & D3DSP_REGNUM_MASK) == surfaceSlot)
                ++surfaceTaps;
            if (blur && op == D3DSIO_TEXLDL && (words[i + 2] & D3DSP_REGNUM_MASK) == historySlot)
            {
                if (samples[historySlot] == 1) centreDepth = nesting;
                else if (nesting > centreDepth) ++blurTaps;
            }
            if (!bounds.Observe(token, words.data() + i, count))
            {
                std::printf("%s has a nonpositive loop limit at byte %zu\n", name, (i - 1) * sizeof(DWORD));
                return false;
            }
            i += count;
        }
        if (neighbours || spread)
        {
            // Indexing the old offset tables emitted 12 or 8 consecutive
            // comparisons inside each iteration of the corresponding ring.
            std::printf("%s %s longest CMP chain %u\n", name, spread ? "spread" : "neighbours", longestRun);
            if (!fillLoop)
            {
                std::printf("%s missing %u-tap fill loop at byte %zu\n", name, spread ? 8u : 12u, start * sizeof(DWORD));
                return false;
            }
            if (longestRun >= (spread ? 8u : 12u)) return false;
            neighbourFill |= neighbours;
            spreadFill |= spread;
        }
        if (water)
        {
            std::printf("%s guarded water normal taps %u\n", name, surfaceTaps);
            if (samples[surfaceSlot] != 3 || surfaceTaps != 3) return false;
            ++waterPasses;
        }
        if (blur)
        {
            std::printf("%s history centre nesting %u, guarded blur taps %u\n", name, centreDepth, blurTaps);
            if (!centreDepth || samples[historySlot] != 5 || blurTaps != 4) return false;
            ++blurPasses;
        }
        if (gtao)
        {
            // Only the azimuth rotates. The normal and both horizon
            // contributions are integrated in the slice basis.
            std::printf("%s GTAO sincos instructions %u\n", name, rotations);
            if (rotations != 1) return false;
            ++gtaoPasses;
        }
        if (skin)
        {
            // Both axes still need the complete near-field profile. The
            // old shader only branched once to reject non-skin or far pixels.
            DWORD taps = 0;
            for (DWORD reads : samples)
                if (reads > taps) taps = reads;
            std::printf("%s skin profile reads %lu, branches %u\n", name, taps, branches);
            if (taps != 17 || branches < 4) return false;
            ++skinFilters;
        }
        if (denoise)
        {
            // Sampler slots can vary. Matched grids need one depth read
            // per distinct colour tap. Half-size colour keeps all depths.
            unsigned full = 0, cross = 0, two = 0;
            for (DWORD reads : samples)
            {
                full += reads == 13;
                cross += reads == 5;
                two += reads == 9;
            }
            generalFilter |= full == 2;
            unitFilter |= full == 1 && cross == 1;
            fullUnitFilter |= cross == 2;
            fullTwoFilter |= two == 2;
            std::printf("%s denoise reads per sampler", name);
            for (DWORD reads : samples)
                if (reads) std::printf(" %lu", reads);
            std::printf("\n");
        }
        checked += bounds.checked;
        start = i - 1;
    }
    if (std::strcmp(name, "AO") == 0) return gtaoPasses == 1;
    std::printf("%s checked %u compiled march limits\n", name, checked);
    return checked != 0 && (std::strcmp(name, "SSR") != 0 ||
        (generalFilter && unitFilter && fullUnitFilter && fullTwoFilter &&
         neighbourFill && spreadFill && skinFilters == 2 && blurPasses >= 3 && waterPasses >= 3));
}

TEST(fxc_loop_guard_follows_the_signed_scalar_consumed_by_break_ge)
{
    // def c63, -192, 5, 0, 0
    // mov r6.w, -c63.x
    // break_ge r3.w, r6.w
    const DWORD definition[]{0xa00f003f,0xc3400000,0x40a00000,0,0};
    DWORD move[]{0x80080006,0xa100003f};
    const DWORD operands[]{0x80ff0003,0x80ff0006};
    MarchBounds bounds;
    CHECK(bounds.Observe(D3DSIO_DEF, definition, 5));
    const auto observe = [&](DWORD source) {
        move[1] = source;
        CHECK(bounds.Observe(D3DSIO_MOV, move, 2));
        return bounds.Observe(0x0203002d, operands, 2);
    };
    CHECK(observe(0xa100003f));  // -(-192)
    CHECK(observe(0xa055003f));  // 5
    CHECK(!observe(0xa155003f)); // -5
    CHECK(!observe(0xa0aa003f)); // zero
    CHECK(bounds.checked == 4);
    move[0] = 0x80040006;       // r6.z, not the compared lane
    CHECK(observe(0xa155003f));
    CHECK(bounds.checked == 4);
}

// Read the SM3 resources used by the game. Count static texture instructions
// per sampler, including those guarded by runtime branches.
static bool ShaderPass(HMODULE plugin, int id, DWORD version, std::initializer_list<DWORD> channels,
    std::initializer_list<DWORD> reads, bool allowPower)
{
    auto info = FindResourceW(plugin, MAKEINTRESOURCEW(id), RT_RCDATA);
    auto loaded = info ? LoadResource(plugin, info) : nullptr;
    auto bytes = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = bytes ? SizeofResource(plugin, info) : 0;
    if (!size || size % sizeof(DWORD)) return false;
    std::vector<DWORD> shader(size / sizeof(DWORD));
    std::memcpy(shader.data(), bytes, size);
    if (shader[0] != version) return false;

    DWORD writes[4]{}, samples[16]{};
    if (channels.size() > 4 || reads.size() > 16) return false;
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
                std::printf("Shader resource %d sampler s%zu expected %lu texture instructions, got %lu\n",
                    id, slot, expected, samples[slot]);
                matched = false;
            }
            return matched;
        }
        const DWORD count = OperandCount(token);
        if (count > shader.size() - i) return false;
        // These full-screen passes must overwrite their destinations without a clear.
        if (op == D3DSIO_TEXKILL) return false;
        // A runtime HDR check can leave a log/exp pair for every SDR channel.
        if (!allowPower && (op == D3DSIO_POW || op == D3DSIO_LOG || op == D3DSIO_EXP)) return false;
        if (!CountTextureRead(op, shader.data() + i, count, samples)) return false;
        if (op != D3DSIO_COMMENT && op != D3DSIO_DCL && count)
        {
            const DWORD dst = shader[i];
            if (RegisterType(dst) == D3DSPR_COLOROUT)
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

static bool PixelPass(HMODULE plugin, int id, std::initializer_list<DWORD> channels,
    std::initializer_list<DWORD> reads, bool allowPower = true)
{
    return ShaderPass(plugin, id, D3DPS_VERSION(3, 0), channels, reads, allowPower);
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
                std::memcmp(bytes, expected.data(), expected.size()) == 0)
            {
                if ((effect.id == 133 || effect.id == 136 || effect.id == 138) && std::strcmp(extension, ".fxo") == 0)
                    return CheckEffectShaders(expected, effect.name);
                return true;
            }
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
    // Both velocity shaders sample a previous pose from s0. An indexed
    // rigid vertex needs one three-row matrix, a blended vertex needs four.
    CHECK(ShaderPass(plugin, IDR_TEMPORAL_VS_SINGLE_BONE, D3DVS_VERSION(3, 0), {}, {3}, true));
    CHECK(ShaderPass(plugin, IDR_TEMPORAL_VS_SKINNED, D3DVS_VERSION(3, 0), {}, {12}, true));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_CAMERA, {rg, red}, {1}));
    CHECK(PixelPass(plugin, IDR_TEMPORAL_PS_CAMERA_DEPTH, {rg, red, red}, {1}));
    // HistoryReceiver reads s2 at the current pixel, then HistoryMotion can sample a foreground neighbour.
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
