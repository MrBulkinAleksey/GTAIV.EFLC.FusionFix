#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace RenderScene::EffectCache
{
    // Reject corrupt lengths before allocating in a 32-bit process.
    // Larger effects can still run directly from the compiler.
    constexpr uint32_t MaxBytes = 64u * 1024u * 1024u;

    inline uint64_t Hash(const void* data, size_t size, uint64_t seed = 0xCBF29CE484222325ull)
    {
        for (size_t i = 0; i < size; ++i)
            seed = (seed ^ static_cast<const uint8_t*>(data)[i]) * 0x100000001B3ull;
        return seed;
    }

    struct Header
    {
        uint32_t version, bytes;
        uint64_t source, options, checksum;

        constexpr bool Matches(uint64_t sourceHash, uint64_t optionHash, uint64_t fileBytes) const
        {
            return version == 1 && bytes && bytes <= MaxBytes && fileBytes == sizeof(Header) + bytes &&
                   source == sourceHash && options == optionHash;
        }
    };
    static_assert(sizeof(Header) == 32);

    // Keep other variants of this source. Recognize only the names the
    // cache writes, including the previous raw bytecode extension.
    constexpr bool Obsolete(std::wstring_view file, std::wstring_view prefix, std::wstring_view source)
    {
        if (!file.starts_with(prefix)) return false;
        file.remove_prefix(prefix.size());
        if (file.size() < 33 || file[16] != L'_' ||
            (file.substr(33) != L".fxcache" && file.substr(33) != L".fxo")) return false;
        constexpr auto digits = L"0123456789ABCDEF";
        const auto tag = file.substr(0, 16);
        return tag != source && tag.find_first_not_of(digits) == std::wstring_view::npos &&
               file.substr(17, 16).find_first_not_of(digits) == std::wstring_view::npos;
    }
}
