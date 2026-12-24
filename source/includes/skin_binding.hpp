#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace SceneSkin
{
    constexpr unsigned MaxBones = 192;

    // Filled in scene priority order. An address alone can outlive its actor.
    struct ReflectedPoses
    {
        struct Entry { uintptr_t entity; int32_t handle; };
        std::array<Entry,8> actors{};
        size_t count = 0;
        uint64_t collected = 0;

        void Add(uintptr_t entity, int32_t handle)
        {
            if (entity && handle >= 0 && !(handle & 0x80) && count < actors.size())
                actors[count++] = {entity,handle};
        }

        int32_t Find(uintptr_t entity, uint64_t now) const
        {
            if (now - collected <= 250)
                for (size_t i = 0; i < count; ++i)
                    if (actors[i].entity == entity) return actors[i].handle;
            return -1;
        }
    };

    using Float3 = std::array<float,3>;
    using WorldMatrix = float[4][4];
    using BoneMask = std::bitset<MaxBones>;

    // Called once for each referenced vertex after the palette remap.
    // The highest weighted index bounds every future pose of this mesh.
    inline bool IncludeBones(BoneMask& used, uint8_t& required, const uint8_t (&weights)[4], const uint8_t (&bones)[4])
    {
        static_assert(MaxBones <= UINT8_MAX);
        if (!(weights[0] | weights[1] | weights[2] | weights[3])) return false;
        for (int j = 0; j < 4; ++j)
        {
            if (!weights[j]) continue;
            if (bones[j] >= MaxBones) return false;
            used[bones[j]] = true;
            if (bones[j] >= required) required = uint8_t(bones[j] + 1);
        }
        return true;
    }

    // Borrowed from the current skeleton sample. A rigid prop has no
    // skin weights to absorb a missing anchor, so omit it on that pose.
    struct AttachmentPose
    {
        std::span<const WorldMatrix> world;
        BoneMask rejected;
        float origin[3]{};

        const WorldMatrix* Anchor(uint32_t bone) const
        {
            if (bone >= world.size() || bone >= MaxBones || rejected[bone]) return nullptr;
            return &world[bone];
        }
    };

    // Expand the original triangle list in draw order. Reuse its input buffer
    // for the distinct vertex IDs needed by per-vertex validation and packing.
    // The write cursor never passes the index currently being read.
    inline std::size_t ExpandDrawIndices(std::span<uint16_t> indices, std::span<uint32_t> triangles,
        std::span<uint8_t> referenced)
    {
        if (triangles.size() != indices.size() || indices.size() % 3) return 0;
        std::ranges::fill(referenced, uint8_t{0});
        std::size_t count = 0;
        for (std::size_t j = 0; j < indices.size(); ++j)
        {
            const auto i = indices[j];
            if (i >= referenced.size()) return 0;
            triangles[j] = i;
            if (referenced[i]) continue;
            referenced[i] = 1;
            indices[count++] = i;
        }
        return count;
    }

    // Native crBoneData translations and POSITION1 share the same strided
    // layout. Validate the entire address range before touching the first row.
    // The adapter guards against pages disappearing during the copy.
    inline bool GatherPositions(Float3* out, uintptr_t base, uint32_t offset, uint32_t stride, uint32_t count)
    {
        constexpr uint32_t bytes = 3 * sizeof(float);
        if (!base || !count || offset > stride || stride - offset < bytes ||
            uint64_t(count-1) * stride + offset + bytes > UINTPTR_MAX - base)
            return false;
        for (uint32_t i = 0; i < count; ++i)
            std::memcpy(out[i].data(), reinterpret_cast<const void*>(base + uintptr_t(i)*stride + offset), bytes);
        return true;
    }

    // Actor meshes can borrow the ordinary allowance too. Charging the
    // reserved portion separately keeps a full actor cache from blocking
    // a world mesh even when there is room in the world allowance.
    struct MeshUsage
    {
        std::size_t total = 0, actors = 0;

        constexpr bool Fits(std::size_t bytes, bool actor, std::size_t regular, std::size_t reserve) const
        {
            const auto dedicated = (std::min)(actors, reserve);
            const auto extra = actor ? reserve - dedicated : 0;
            return total - dedicated <= regular && bytes <= regular - (total - dedicated) + extra;
        }

        constexpr void Add(std::size_t bytes, bool actor)
        {
            total += bytes;
            if (actor) actors += bytes;
        }

        constexpr void Remove(std::size_t bytes, bool actor)
        {
            total -= bytes;
            if (actor) actors -= bytes;
        }
    };

    // Reserve all component palettes together. A failed reservation
    // leaves space for the next, smaller actor.
    constexpr bool ReservePose(std::size_t& available, std::size_t parts, std::size_t recordBytes)
    {
        if (!parts || !recordBytes || parts > available / recordBytes) return false;
        available -= parts * recordBytes;
        return true;
    }

    // Use the same cadence for head, clothing and limbs. Pool addresses
    // are aligned so mix away the low bits before selecting a frame.
    constexpr uint64_t PosePhase(uint32_t owner, uint64_t mesh)
    {
        return owner ? (uint64_t(owner) * 2654435761u) >> 16 : mesh;
    }

    // D3DCOLOR fetches BGRA bytes as RGBA. The weight and index
    // declarations are independent, including single-index rigid parts.
    inline void Decode(uint8_t (&weights)[4], uint8_t (&indices)[4],
        bool colorWeights, bool colorIndices, bool rigid)
    {
        if (colorIndices) std::swap(indices[0], indices[2]);
        if (rigid)
        {
            weights[0] = 255;
            weights[1] = weights[2] = weights[3] = 0;
        }
        else if (colorWeights) std::swap(weights[0], weights[2]);
    }

    inline bool Resolve(uint8_t (&bones)[4], const uint8_t (&weights)[4],
        const uint8_t (&indices)[4], std::span<const uint16_t> remap)
    {
        // dxrskin uses the bind position for totals below 1% of full
        // weight. Reject that mixed coordinate space for animated meshes.
        if (weights[0] + weights[1] + weights[2] + weights[3] < 3) return false;
        for (int j = 0; j < 4; ++j)
        {
            bones[j] = 0;
            if (!weights[j]) continue;
            const auto index = indices[j];
            if (!remap.empty() && index >= remap.size()) return false;
            const unsigned bone = remap.empty() ? index : remap[index];
            if (bone >= MaxBones) return false;
            bones[j] = static_cast<uint8_t>(bone);
        }
        return true;
    }

    // A pickup can use a skinned declaration for a rigid object. Its
    // positions are already in model space only for an identity root.
    inline bool RigidObjectRoot(unsigned count, std::span<const uint16_t> palette, const float (&bind)[4][4])
    {
        if (count != 1 || palette.size() != 1 || palette.front() != 0) return false;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                if (!(std::abs(bind[r][c] - (r == c ? 1.f : 0.f)) <= 1.e-6f)) return false;
        return true;
    }

    // The chassis inverse used for wheels, occupants and skinned panels
    // is a transpose. The live 4x4 and the compact 4x3 share the same XYZ.
    template<std::size_t Columns>
    inline bool RigidChassis(const float (&root)[4][Columns])
    {
        static_assert(Columns >= 3);
        for (int i = 0; i < 3; ++i)
        {
            if (!std::isfinite(root[3][i])) return false;
            for (int j = i; j < 3; ++j)
            {
                float dot = 0.f;
                for (int k = 0; k < 3; ++k) dot += root[i][k] * root[j][k];
                if (!(std::abs(dot - (i == j ? 1.f : 0.f)) <= 0.001f)) return false;
            }
        }
        return true;
    }

    struct WheelBone
    {
        uint16_t boneIndex;
        bool front, right;
    };

    // A model index can survive a streamed skeleton replacement. A failed
    // name read leaves usable wheels for this snapshot only. Do not cache
    // that partial scan or confuse an inaccessible name with an unnamed bone.
    struct WheelLayout
    {
        struct Source
        {
            uintptr_t model, skeletonData, bones;
            uint16_t count;
            bool operator==(const Source&) const = default;
        };
        Source cached{};
        std::vector<WheelBone> wheels;

        template<class Copy>
        bool Resolve(Source source, Copy copy)
        {
            if (!source.model || !source.skeletonData || !source.bones || !source.count || source.count > MaxBones ||
                uintptr_t(source.count)*0xE0u > UINTPTR_MAX-source.bones) return false;
            if (source == cached) return true;
            cached = {};
            wheels.clear();
            bool complete = true, named = false;
            for (uint16_t b = 0; b < source.count; ++b)
            {
                uintptr_t address{};
                if (!copy(&address,source.bones + uintptr_t(b)*0xE0u,sizeof(address)))
                {
                    complete = false;
                    continue;
                }
                if (!address) continue;
                char name[8];
                if (!copy(name,address,sizeof(name)))
                {
                    complete = false;
                    continue;
                }
                named |= name[0] != 0;
                if (std::memcmp(name,"wheel_",6) == 0)
                    wheels.push_back({b,name[6] == 'f' || name[7] == 'f',name[6] == 'r'});
            }
            if (complete && named) cached = source;
            return true;
        }
    };

    // The skeleton and the rendered chassis may come from different frames.
    // Compose their rotations once for every wheel on the vehicle. Subtract
    // the sampled origin before rotating to retain small suspension offsets.
    struct ChassisTransform
    {
        float rotation[3][3];
        Float3 sampled, rendered;

        ChassisTransform(const WorldMatrix& root, const float (&placement)[3][4])
        {
            for (int r = 0; r < 3; ++r)
            {
                sampled[r] = root[3][r];
                rendered[r] = placement[r][3];
                for (int k = 0; k < 3; ++k)
                    rotation[r][k] = placement[r][0]*root[0][k] + placement[r][1]*root[1][k] + placement[r][2]*root[2][k];
            }
        }

        float Rotate(int row, const float* v) const
        {
            const auto& axis = rotation[row];
            return axis[0]*v[0] + axis[1]*v[1] + axis[2]*v[2];
        }

        bool Wheel(const WorldMatrix& bone, float width, float radius, float (&out)[3][4]) const
        {
            const float hub[]{bone[3][0]-sampled[0], bone[3][1]-sampled[1], bone[3][2]-sampled[2]};
            const float distance2 = hub[0]*hub[0] + hub[1]*hub[1] + hub[2]*hub[2];
            if (!(distance2 >= 0.04f && distance2 <= 40.f*40.f)) return false;
            for (int r = 0; r < 3; ++r)
            {
                out[r][0] = Rotate(r,bone[0])*width;
                out[r][1] = Rotate(r,bone[1])*radius;
                out[r][2] = Rotate(r,bone[2])*radius;
                out[r][3] = rendered[r] + Rotate(r,hub);
            }
            return true;
        }
    };

    // The untextured cylinder has no tread to track. Rotate its YZ plane
    // so the same vertex stays lowest relative to the chassis throughout
    // a revolution. Preserve the hub, axle, handedness and radial extent.
    inline void AlignWheelProxy(float (&wheel)[3][4], const float (&chassis)[3][4])
    {
        float s = 0.f, c = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            s += wheel[i][1]*chassis[i][2];
            c += wheel[i][2]*chassis[i][2];
        }
        const float length2 = s*s + c*c;
        // A nearly vertical axle has no reliable contact direction.
        if (!(length2 > 1e-8f) || !std::isfinite(length2)) return;
        const float inv = 1.f/std::sqrt(length2);
        c *= inv;
        s *= inv;
        for (auto& row : wheel)
        {
            const float y = row[1], z = row[2];
            row[1] = c*y - s*z;
            row[2] = s*y + c*z;
        }
    }

    // RAGE hides an optional vehicle component by collapsing all three
    // axes onto the chassis (or onto the part's local mount within the vehicle).
    // The fourth column is padding in the live pose.
    inline bool CollapsedAtRoot(const WorldMatrix& world, const float (&root)[3])
    {
        float distance2 = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            const float delta = world[3][i] - root[i];
            if (!std::isfinite(delta)) return false;
            distance2 += delta * delta;
            for (int j = 0; j < 3; ++j)
                if (world[i][j] != 0.f) return false;
        }
        return distance2 <= 16.f;
    }

    // Test the live translation before removing the chassis origin. Local
    // zero is valid on rigid parts. Both hide rules can match at world zero.
    template<class ReadName>
    inline bool HiddenVehiclePart(const WorldMatrix& world, const float (&root)[3],
        bool knownWindow, bool usable, ReadName readName)
    {
        const bool atOrigin = world[3][0] == 0.f && world[3][1] == 0.f && world[3][2] == 0.f;
        if (atOrigin && knownWindow) return true;
        const bool extra = !usable && CollapsedAtRoot(world,root);
        if (!atOrigin && !extra) return false;
        char buffer[24]{};
        if (!readName(buffer,sizeof(buffer)-1)) return false;
        const std::string_view name(buffer);
        if (atOrigin && (name == "windscreen" || name == "windscreen_r" || name == "window_lf" ||
            name == "window_rf" || name == "window_lr" || name == "window_rr")) return true;
        if (!extra || !name.starts_with("extra_") || name.size() == 6) return false;
        for (char c : name.substr(6))
            if (c < '0' || c > '9') return false;
        return true;
    }

    // Reject uninitialised and stale world transforms before subtracting
    // the entity origin. A large translation can still be perfectly finite.
    inline bool UsableBone(const float (&world)[4][4], const float (&root)[3], bool vehicle)
    {
        float distance2 = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            const float delta = world[3][i] - root[i];
            distance2 += delta * delta;
            const auto& row = world[i];
            const float length2 = row[0]*row[0] + row[1]*row[1] + row[2]*row[2];
            if (!(length2 > 1e-8f && length2 < 64.f)) return false;
        }
        const float reach = vehicle ? 36.f : 6.f;
        return distance2 <= reach * reach;
    }
}
