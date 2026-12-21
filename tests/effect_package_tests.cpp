#ifdef _WIN32
#include "check.hpp"
#include <Windows.h>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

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
    FreeLibrary(plugin);
}
#endif
