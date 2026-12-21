#pragma once

#include <cmath>
#include <cstdint>

namespace GtaIV
{
    // gta_vehicle_tire VS1 (draw) and VS3 (deferred_draw). The skinned
    // variants use a bone palette and the world-depth variants do not
    // produce the scene G-buffer.
    constexpr bool RigidTireShader(uint32_t shader)
    {
        return shader == 2760 || shader == 2762;
    }

    struct WheelPose
    {
        // Four transform rows, two optional tyre deformation parameters,
        // four WVP rows and the projection jitter plus deformation flag.
        static constexpr unsigned Registers = 11;
        float data[Registers * 4]{};

        const float* Center() const { return data + 12; }

        bool Valid() const
        {
            for (float value : data)
                if (!std::isfinite(value)) return false;
            return true;
        }

        bool Changed(const WheelPose& previous) const
        {
            // The camera and its jitter alone need no object replay.
            if (data[42] != previous.data[42]) return true;
            const int count = data[42] != 0.f ? 24 : 16;
            for (int i = 0; i < count; ++i)
                if (data[i] != previous.data[i]) return true;
            return false;
        }
    };
}
