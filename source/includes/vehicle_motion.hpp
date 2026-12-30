#pragma once

#include "renderer/acceleration.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace GtaIV
{
    // A skinned chassis has the body translation split between the
    // world matrix and the first three columns of the root bone.
    inline void ChassisOrigin(const float* world, const float* root, float (&position)[3])
    {
        const bool rows = std::abs(world[12])+std::abs(world[13])+std::abs(world[14]) >=
            std::abs(world[3])+std::abs(world[7])+std::abs(world[11]);
        for (int i=0; i<3; ++i)
            position[i] = world[rows ? 12+i : i*4+3] + (root ? root[i*4+3] : 0.f);
    }

    // gta_vehicle_tire VS1 (draw) and VS3 (deferred_draw). The skinned
    // variants use a bone palette and the world-depth variants do not
    // produce the scene G-buffer.
    constexpr bool RigidTireShader(uint32_t shader)
    {
        return shader == 2760 || shader == 2762;
    }

    constexpr bool SkinnedTireShader(uint32_t shader)
    {
        return shader == 2761 || shader == 2763;
    }

    constexpr bool RigidRimShader(uint32_t shader)
    {
        return shader == 2728 || shader == 2730 || shader == 2737 || shader == 2739;
    }

    constexpr bool RimShader(uint32_t shader)
    {
        return RigidRimShader(shader) || shader == 2729 || shader == 2731 || shader == 2738 || shader == 2740;
    }

    // A vertex declaration can expose channels the active shader ignores.
    // Both rims families and the tyre VS2/VS4 read only BLENDINDICES0.x.
    enum class MotionPath { Rigid, Tire, SingleBone, Weighted, MissingIndices };

    constexpr MotionPath VehicleMotionPath(uint32_t shader, bool indices, bool weights)
    {
        if (RigidTireShader(shader)) return MotionPath::Tire;
        if (RigidRimShader(shader))
            return MotionPath::Rigid;
        if (SkinnedTireShader(shader) || RimShader(shader))
            return indices ? MotionPath::SingleBone : MotionPath::MissingIndices;
        if (!indices) return MotionPath::Rigid;
        return weights ? MotionPath::Weighted : MotionPath::SingleBone;
    }

    // A shared index buffer can address several parts of one vertex buffer.
    // The stream binding and signed base vertex can split the same byte
    // displacement differently between draws.
    struct MotionStream
    {
        int64_t origin;
        uint32_t stride;
        uint8_t topology, positionType;
        bool singleBone;

        static constexpr MotionStream From(uint32_t offset, uint32_t stride, int32_t baseVertex,
            uint16_t elementOffset, uint8_t topology, uint8_t positionType, bool singleBone = false)
        {
            return { int64_t(baseVertex) * stride + offset + elementOffset, stride, topology, positionType, singleBone };
        }

        constexpr bool operator==(const MotionStream&) const = default;
    };

    // Equal meshes must have the same primitive count. One bit per
    // bucket can rule out a match or a second candidate, never confirm
    // identity. Counts that collide simply keep the full search.
    class MotionDrawCounts
    {
        uint32_t seen = 0, repeated = 0;
        static constexpr uint32_t Bit(uint32_t primitives) { return 1u << (primitives & 31u); }

    public:
        constexpr void Add(uint32_t primitives)
        {
            const auto bit = Bit(primitives);
            repeated |= seen & bit;
            seen |= bit;
        }

        constexpr bool Possible(uint32_t primitives) const { return (seen & Bit(primitives)) != 0; }
        constexpr bool MayRepeat(uint32_t primitives) const { return (repeated & Bit(primitives)) != 0; }
    };

    // Append-only pose pools keep offsets stable across reallocations.
    // Discard the result at the end of each capture, before the pools swap.
    class MotionPoseComparison
    {
        int32_t current = -1, previous = -1;
        bool changed = false;

    public:
        template<class Compare>
        bool NeedsReplay(int32_t now, int32_t prior, bool available, bool& partialMotion, Compare compare)
        {
            // Without vertex texture replay, a changed palette leaves only
            // rigid motion. Once coverage is partial, no more comparisons
            // are needed unless we can actually replay a pose.
            if (!available && partialMotion) return false;
            if (current != now || previous != prior)
            {
                changed = compare();
                current = now;
                previous = prior;
            }
            if (changed && !available) partialMotion = true;
            return changed && available;
        }
    };

    // One entry per previous palette. Reserve the original before spending
    // spare rows on tyre variants. A row used only by one tyre pose can
    // receive its final contents directly, even when the atlas is full.
    class MotionPaletteRows
    {
        int32_t base = -1, exclusive = -1, last = -1, adjusted = -1;

    public:
        int32_t Base() const { return base; }

        // A negative current pose requests the unmodified palette.
        // Return true exactly when the original needs to be written.
        bool Reserve(int32_t current, int32_t& rows, int32_t capacity)
        {
            if (base < 0)
            {
                if (rows >= capacity) return false;
                base = rows++;
                exclusive = current;
                return current < 0;
            }
            if (exclusive < 0 || exclusive == current) return false;
            exclusive = -1;
            return true;
        }

        // Current offsets are append-only in draw order. Interleaved
        // submeshes can still point at the same pair of endpoints.
        template<class Upload>
        int32_t TireRow(int32_t current, int32_t& rows, int32_t capacity, Upload upload)
        {
            if (base < 0 || current < 0) return -1;
            if (last == current) return adjusted;
            last = current;
            adjusted = -1;
            if (exclusive == current)
            {
                if (upload(base,true)) adjusted = base;
            }
            else if (rows < capacity && upload(rows,false))
                adjusted = rows++;
            return adjusted;
        }
    };

    struct WheelPose
    {
        // Four transform rows, two optional tyre deformation parameters,
        // four WVP rows and the projection jitter plus deformation flag.
        static constexpr unsigned Registers = 11;
        float data[Registers * 4]{};

        const float* Center() const { return data + 12; }

        static constexpr float Dot3(const float* a, const float* b)
        {
            return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
        }

        // c67 is relative to the vehicle. Suspension and steering can
        // move the hub a little, but a jump to another axle or across
        // the chassis is less reliable than dropping one history sample.
        static constexpr bool CanTrack(float distanceSquared)
        {
            constexpr float maxHubTravel = 0.6f;
            return distanceSquared >= 0.f && distanceSquared <= maxHubTravel * maxHubTravel;
        }

        // A rigid tyre replays today's vertices at both endpoints. A buffer
        // or LOD change can reuse the transform only in the same hub frame.
        // Allow small suspension and steering changes, and arbitrary spin.
        bool CompatibleHub(const WheelPose& previous, float maxTravel = 0.15f, float minAxleCosSq = 0.95f) const
        {
            const auto* old = previous.data;
            const float dx = data[12]-old[12], dy = data[13]-old[13], dz = data[14]-old[14];
            if (!(dx*dx + dy*dy + dz*dz <= maxTravel*maxTravel) || data[42] != old[42]) return false;
            for (int i = 0; i < 12; i += 4)
            {
                const float a = Dot3(data+i,data+i), b = Dot3(old+i,old+i);
                if (!(a >= 0.98f*b && b >= 0.98f*a)) return false;
            }
            const float axle = Dot3(data,old);
            return axle > 0.f && axle*axle >= minAxleCosSq*Dot3(data,data)*Dot3(old,old) &&
                RenderScene::BasisDeterminant(data,data+4,data+8) *
                RenderScene::BasisDeterminant(old,old+4,old+8) > 0.f;
        }

        void FinishCapture(float x, float y, bool deformed)
        {
            // Both native tire shaders read only XYZ from c64..c67.
            // Normalize padding before validation and pose comparisons.
            data[3] = data[7] = data[11] = data[15] = 0.f;
            data[40] = x;
            data[41] = y;
            data[42] = deformed ? 1.f : 0.f;
        }

        bool SameUpload(const WheelPose& other) const
        {
            // Replaying the same wheel also requires its exact clip matrix
            // and raster offset, even though neither implies object motion.
            return std::memcmp(data, other.data, sizeof(data)) == 0;
        }

        // The tire shader computes radius in local YZ, so X is the axle.
        // A straight midpoint between two tread positions shrinks the radius
        // by cos(spin/2). At half a turn it lands on the hub. For fast spin
        // give interpolation the motion of the rolling silhouette instead.
        // Apply only to a temporary previous pose, never the pose history.
        bool StabilizeSpin(const WheelPose& current)
        {
            float basis[2][3][3], scale[3]{};
            for (int i = 0; i < 2; ++i)
            {
                auto& axes = basis[i];
                for (int row = 0; row < 3; ++row)
                {
                    const auto* v = (i ? current.data : data) + 4*row;
                    const float length = std::sqrt(Dot3(v,v));
                    if (!(length > 1e-6f) || !std::isfinite(length)) return false;
                    if (!i) scale[row] = length;
                    for (int k = 0; k < 3; ++k) axes[row][k] = v[k]/length;
                }
                for (int row = 0; row < 3; ++row)
                    if (std::abs(Dot3(axes[row],axes[(row+1)%3])) > 0.02f) return false;
            }
            const auto& old = basis[0];
            const auto& now = basis[1];
            if (RenderScene::BasisDeterminant(old[0],old[1],old[2]) *
                RenderScene::BasisDeterminant(now[0],now[1],now[2]) < 0.f) return false;
            const float steering = Dot3(old[0],now[0]);
            if (!(steering > 0.5f)) return false;

            // Best in-plane rotation of the old radial axes onto the current
            // pair. Summing both projections cancels the steering component.
            const float c = Dot3(old[1],now[1]) + Dot3(old[2],now[2]);
            const float s = Dot3(old[2],now[1]) - Dot3(old[1],now[2]);
            const float norm = std::sqrt(c*c+s*s);
            // Leave only very slow creep (< 3 deg/frame) intact. Fade out the
            // twist by 8 degrees so FG keeps a steady wheel silhouette at all
            // driving speeds without mid-speed twitching.
            constexpr float cosStart = 0.99862953f; // cos(3 deg)
            constexpr float cosFull  = 0.99026807f; // cos(8 deg)
            if (!(norm > 1e-6f) || c >= cosStart*norm) return false;
            const float t = (std::min)(1.f,(cosStart-c/norm)/(cosStart-cosFull));
            const float blend = t*t*(3.f-2.f*t);
            const float x = norm + blend*(c-norm), y = blend*s;
            const float inv = 1.f / std::sqrt(x*x+y*y);
            if (data[42] != 0.f)
            {
                // VS3 adds c68.yz in local space before applying c65/c66.
                // Express that displacement in the adjusted axes so a flat
                // spot still pushes toward the road normal, even on a turn.
                const float dy = data[17]*scale[1], dz = data[18]*scale[2];
                const float shapeY = (x*dy + y*dz)*inv / scale[1];
                const float shapeZ = (x*dz - y*dy)*inv / scale[2];
                if (!std::isfinite(shapeY) || !std::isfinite(shapeZ)) return false;
                data[17] = shapeY;
                data[18] = shapeZ;
            }
            for (int k = 0; k < 3; ++k)
            {
                data[4+k] = scale[1]*inv*(x*old[1][k] + y*old[2][k]);
                data[8+k] = scale[2]*inv*(x*old[2][k] - y*old[1][k]);
            }
            return true;
        }

        bool Valid() const
        {
            for (float value : data)
                if (!std::isfinite(value)) return false;
            // A collapsed wheel can keep c67 at the hub. Matching it by
            // position would pull the entire tyre to that point on replay.
            return RenderScene::UsableBasis(data,data + 4,data + 8);
        }

        // All vertices map to c67 even with tyre deformation enabled.
        // A flat or corrupt matrix can still cover pixels and is different.
        bool CollapsedToPoint() const
        {
            for (int row = 0; row < 3; ++row)
                for (int axis = 0; axis < 3; ++axis)
                    if (data[4*row + axis] != 0.f) return false;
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

    // VS2/VS4 multiply a position by three float4 columns. The palette
    // can include unrelated or unused bones. Only change a rolling pair
    // with a stable local origin, scale, axle and handedness. A large
    // shift can mean the mesh spins about an offset bind-space pivot.
    template<std::size_t N>
    bool StabilizeTirePalette(float (&replay)[N], const float* current)
    {
        static_assert(N % 12 == 0);
        bool changed = false;
        for (std::size_t i = 0; i < N; i += 12)
        {
            if (!std::memcmp(replay+i,current+i,12*sizeof(float))) continue;
            WheelPose old, now;
            for (int k = 0; k < 3; ++k)
                for (int row = 0; row < 4; ++row)
                {
                    old.data[4*row+k] = replay[i+4*k+row];
                    now.data[4*row+k] = current[i+4*k+row];
                }
            if (!now.CompatibleHub(old, 0.35f, 0.75f) || !old.StabilizeSpin(now)) continue;
            for (int k = 0; k < 3; ++k)
            {
                replay[i+4*k+1] = old.data[4+k];
                replay[i+4*k+2] = old.data[8+k];
            }
            changed = true;
        }
        return changed;
    }
}
