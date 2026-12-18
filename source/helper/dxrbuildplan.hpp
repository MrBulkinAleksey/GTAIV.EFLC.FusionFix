#pragma once

#include "renderer/scene.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <vector>

// CPU decisions shared by the live and offline DXR scene builders.
namespace DxrScene
{
    // The four bits match the output lists of GatherInstances. The visibility
    // masks below are DXR InstanceMask values, not the output list indices.
    struct TopPlan
    {
        static constexpr uint32_t Panes = 1, Emitters = 2, Shadows = 4, World = 8;
        static constexpr uint32_t ReflectorMask = 0x40;
        static constexpr uint32_t MediumMask = 0x80;
        static constexpr uint32_t WorldMask = 1 | 8 | 16 | 32 | ReflectorMask | MediumMask; // GatherInstances

        // RX 7600M XT on the Windows driver faults in the main TLAS build
        // after warm-up, including with CPU subset generation. Keep the
        // exact instance count and restrict refits to motion packets there.
        static constexpr bool SupportsStableTop(uint32_t vendor, uint32_t device, bool radv)
        {
            return radv || vendor != 0x1002u || device != 0x7480u;
        }

        // Only the unpacked world has spare descriptors. Round to two
        // upload blocks so small streaming changes can use PERFORM_UPDATE.
        static constexpr uint32_t Capacity(uint32_t count, bool stable)
        {
            constexpr uint32_t block = 128u;
            static_assert(RenderScene::MaxInstances % block == 0);
            if (!stable || count < 512u) return count;
            return (count + block - 1u) & ~(block - 1u);
        }

        static constexpr uint32_t Lists(uint32_t masks)
        {
            return ((masks & 10) ? Panes : 0u) | ((masks & 4) ? Emitters : 0u) |
                   ((masks & 1) ? Shadows : 0u) | ((masks & WorldMask) ? World : 0u);
        }

        // A mask or layout change moves the packed ranges. Write every
        // active list in that case. In-place BLAS refits keep addresses.
        uint32_t build, gather;
        constexpr TopPlan(bool layoutChanged, uint32_t descriptorMasks, uint32_t poseMasks)
            : build(layoutChanged ? 15u : Lists(descriptorMasks | poseMasks)),
              gather(layoutChanged ? 15u : Lists(descriptorMasks)) {}

        constexpr bool Main(bool compact) const { return !compact || (build & World); }
    };

    struct LampCaster
    {
        float low[3]{}, high[3]{};
        uint32_t key{};

        bool Overlaps(const float* position, float radius) const
        {
            for (int axis = 0; axis < 3; ++axis)
                if (high[axis] < position[axis]-radius || low[axis] > position[axis]+radius) return false;
            return true;
        }
    };

    struct PoseState
    {
        bool deform = false;
        std::vector<uint8_t> pose; // Exact GPU input for the resident BLAS.
        std::array<uint64_t,3> weightedBones{};
        size_t bindPaletteBytes = 0;
        size_t pendingPose = 0;

        bool SameWeightedPose(const uint8_t* palette, size_t bytes) const
        {
            if (deform || pose.size() != bytes || bindPaletteBytes != bytes) return false;
            for (size_t word = 0; word < weightedBones.size(); ++word)
                for (auto mask = weightedBones[word]; mask; mask &= mask-1)
                {
                    const size_t offset = (64*word + std::countr_zero(mask))*48;
                    if (offset >= bytes || std::memcmp(pose.data()+offset, palette+offset, 48)) return false;
                }
            return true;
        }
    };

    // Palette records have packet lifetime. Resolve repeated writes before
    // comparing with the resident pose or reserving any GPU staging memory.
    template<class Mesh>
    struct PosePlan
    {
        struct Job
        {
            Mesh* target;
            uint64_t id;
            const uint8_t* palette;
            uint32_t bones;
            bool deform;
        };
        std::vector<Job> jobs;
        uint64_t uploadBytes = 0, scratchBytes = 0;
        uint32_t unchanged = 0, unweighted = 0, replaced = 0;

        void Begin()
        {
            jobs.clear();
            uploadBytes = scratchBytes = 0;
            unchanged = unweighted = replaced = 0;
        }

        void Queue(Mesh& mesh, const RenderScene::Geometry& g, const uint8_t* palette)
        {
            const Job job{&mesh,g.Id,palette,g.Reserved,(g.Flags & RenderScene::GeometryFlags::Deform) != 0};
            // A cached index from an earlier packet is only a hint.
            if (mesh.pendingPose < jobs.size() && jobs[mesh.pendingPose].target == &mesh)
            {
                jobs[mesh.pendingPose] = job;
                ++replaced;
                return;
            }
            mesh.pendingPose = jobs.size();
            jobs.push_back(job);
        }

        template<class Keep>
        void Prepare(bool weighted, Keep keep)
        {
            size_t count = 0;
            for (const auto& job : jobs)
            {
                if (!keep(job.id)) continue;
                const auto& mesh = *job.target;
                const auto size = job.bones * 48u;
                if (mesh.deform == job.deform && mesh.pose.size() == size &&
                    !std::memcmp(mesh.pose.data(),job.palette,size))
                    ++unchanged;
                else if (weighted && !job.deform && mesh.SameWeightedPose(job.palette,size))
                    ++unweighted;
                else
                {
                    jobs[count++] = job;
                    uploadBytes += size;
                    scratchBytes = ((scratchBytes + 255) & ~uint64_t(255)) + mesh.updateScratchBytes;
                }
            }
            jobs.resize(count);
        }
    };
}
