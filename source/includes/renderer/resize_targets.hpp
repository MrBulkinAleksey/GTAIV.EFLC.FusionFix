#pragma once

#include <array>
#include <cstddef>

namespace RenderScene
{
    // Called before the owner tears down its active targets. Only outstanding
    // bridge copies need a reference beyond normal render-thread teardown.
    template<class Resource, std::size_t N, class Complete>
    void RetainPendingCopies(std::array<Resource*, N>& inputs, Complete complete)
    {
        for (auto*& input : inputs)
        {
            if (!input) continue;
            if (complete(input)) input = nullptr;
            else input->AddRef();
        }
    }

    // After the scene event, each resource can retire independently. A slow
    // copy must not keep the entire previous G-buffer allocation alive.
    template<class Targets, class Complete>
    bool CollectResizeTargets(Targets& targets, Complete complete)
    {
        bool empty = true;
        for (auto*& target : targets)
        {
            if (!target) continue;
            if (complete(target))
            {
                target->Release();
                target = nullptr;
            }
            else empty = false;
        }
        return empty;
    }
}
