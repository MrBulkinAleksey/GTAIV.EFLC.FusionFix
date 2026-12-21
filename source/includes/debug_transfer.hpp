#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace DebugTransfer
{
    // One JSON string, even when the file is larger than a contiguous
    // allocation in the game's address space. Only the last block pads.
    inline constexpr size_t BlockBytes = 12 * 1024;
    static_assert(BlockBytes % 3 == 0);

    template<class Read, class Write>
    bool WriteBase64(size_t size, Read read, Write write)
    {
        static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::array<char, BlockBytes / 3 * 4> encoded;
        for (size_t offset = 0; offset < size;)
        {
            const size_t count = (std::min)(size - offset, BlockBytes);
            const uint8_t* bytes = read(offset, count);
            if (!bytes) return false;
            size_t used = 0;
            for (size_t i = 0; i < count; i += 3)
            {
                const uint32_t chunk = uint32_t(bytes[i]) << 16 | (i + 1 < count ? uint32_t(bytes[i + 1]) << 8 : 0) |
                    (i + 2 < count ? uint32_t(bytes[i + 2]) : 0);
                encoded[used++] = table[chunk >> 18 & 63];
                encoded[used++] = table[chunk >> 12 & 63];
                encoded[used++] = i + 1 < count ? table[chunk >> 6 & 63] : '=';
                encoded[used++] = i + 2 < count ? table[chunk & 63] : '=';
            }
            if (!write(std::string_view(encoded.data(), used))) return false;
            offset += count;
        }
        return true;
    }
}
