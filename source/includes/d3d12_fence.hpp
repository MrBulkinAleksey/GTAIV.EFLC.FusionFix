#pragma once

#include <d3d12.h>
#include <cstdint>

namespace D3D12Sync
{
    // One waiting thread per auto-reset event. A timed-out registration can
    // still wake a subsequent wait, even for a different fence. Recheck the
    // requested timeline on each wake without extending the original timeout.
    inline bool WaitPending(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD timeout, UINT64& completed)
    {
        if (!event || FAILED(fence->SetEventOnCompletion(value, event))) return false;
        const auto deadline = GetTickCount64() + timeout;
        for (;;)
        {
            const auto now = GetTickCount64();
            const auto wait = now < deadline ?
                WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) : WAIT_TIMEOUT;
            completed = fence->GetCompletedValue();
            if (completed >= value) return completed != UINT64_MAX;
            if (wait != WAIT_OBJECT_0) return false;
        }
    }

    inline bool WaitForFence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD timeout, bool* pending = nullptr)
    {
        if (value == UINT64_MAX)
        {
            if (pending) *pending = false;
            return false;
        }
        auto completed = fence->GetCompletedValue();
        if (pending) *pending = completed < value;
        if (completed >= value) return completed != UINT64_MAX;
        return WaitPending(fence, value, event, timeout, completed);
    }
}
