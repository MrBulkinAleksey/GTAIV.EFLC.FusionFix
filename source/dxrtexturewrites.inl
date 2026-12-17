// Device callbacks may run on streaming threads. Only the publisher owns the
// texture tiers. Remember identities here, never retain a device resource.
namespace TextureWrites
{
    struct State
    {
        unsigned references = 0;
        uint32_t writableLevels = 0, revision = 0;
        bool dirty = false;
    };
    std::mutex mutex;
    std::unordered_map<uintptr_t,State> watched;
    std::atomic<bool> pending{false};
    uint64_t nextDrain = 0;

    void Watch(uintptr_t id)
    {
        if (!id) return;
        std::lock_guard lock(mutex);
        ++watched[id].references;
    }

    void Forget(uintptr_t id)
    {
        if (!id) return;
        std::lock_guard lock(mutex);
        const auto it = watched.find(id);
        if (it != watched.end() && !--it->second.references) watched.erase(it);
    }

    void Reset()
    {
        std::lock_guard lock(mutex);
        watched.clear();
        pending = false;
        nextDrain = 0;
    }

    uint32_t Revision(uintptr_t id)
    {
        std::lock_guard lock(mutex);
        auto it = watched.find(id);
        return it == watched.end() ? 0u : it->second.revision;
    }

    void Written(IDirect3DBaseTexture9* texture)
    {
        if (!texture || !reflectionsEnabled.load(std::memory_order_relaxed)) return;
        std::lock_guard lock(mutex);
        auto it = watched.find(reinterpret_cast<uintptr_t>(texture));
        if (it == watched.end()) return;
        ++it->second.revision;
        it->second.dirty = true;
        pending.store(true,std::memory_order_release);
    }

    // A newly allocated effect texture can reuse the address of a released
    // object between draws. Mark the resource, without retaining it in the cache.
    void Identify(IDirect3DTexture9* texture)
    {
        static constexpr GUID tag{0x63281648,0x4467,0x451b,{0x84,0x79,0xd4,0x2a,0x46,0xca,0xad,0xe1}};
        DWORD marker = 0, bytes = sizeof(marker);
        if (texture->GetPrivateData(tag,&marker,&bytes) == D3DERR_NOTFOUND)
        {
            marker = 1;
            if (SUCCEEDED(texture->SetPrivateData(tag,&marker,sizeof(marker),0)))
                Written(texture);
        }
    }

    using LockFn = HRESULT(__stdcall*)(IDirect3DTexture9*,UINT,D3DLOCKED_RECT*,const RECT*,DWORD);
    using UnlockFn = HRESULT(__stdcall*)(IDirect3DTexture9*,UINT);
    LockFn originalLock = nullptr;
    UnlockFn originalUnlock = nullptr;

    HRESULT __stdcall Lock(IDirect3DTexture9* texture,UINT level,D3DLOCKED_RECT* result,const RECT* rect,DWORD flags)
    {
        const auto hr = originalLock(texture,level,result,rect,flags);
        if (SUCCEEDED(hr) && !(flags & D3DLOCK_READONLY) && level < 32)
        {
            std::lock_guard lock(mutex);
            auto it = watched.find(reinterpret_cast<uintptr_t>(texture));
            if (it != watched.end()) it->second.writableLevels |= 1u << level;
        }
        return hr;
    }

    HRESULT __stdcall Unlock(IDirect3DTexture9* texture,UINT level)
    {
        bool written = false;
        if (level < 32)
        {
            std::lock_guard lock(mutex);
            auto it = watched.find(reinterpret_cast<uintptr_t>(texture));
            if (it != watched.end())
            {
                written = (it->second.writableLevels & (1u << level)) != 0;
                it->second.writableLevels &= ~(1u << level);
            }
        }
        const auto hr = originalUnlock(texture,level);
        if (written && SUCCEEDED(hr)) Written(texture);
        return hr;
    }

    void ObserveLocks(IDirect3DTexture9* texture)
    {
        // Called on the publisher thread after a successful GetLevelDesc.
        if (originalLock) return;
        auto** table = *reinterpret_cast<void***>(texture);
        PatchVTable(table,20,originalUnlock,&Unlock);
        PatchVTable(table,19,originalLock,&Lock);
    }

    // Coalesce writes from the same frame and rate-limit readback requests.
    // A final write stays pending even if the source stops animating.
    bool Drain(uint64_t now,std::unordered_set<uintptr_t>& changes)
    {
        if (!pending.load(std::memory_order_acquire) || now < nextDrain) return false;
        std::lock_guard lock(mutex);
        changes.clear();
        bool deferred = false;
        for (auto& [id,state] : watched)
        {
            if (!state.dirty) continue;
            if (state.writableLevels) { deferred = true; continue; }
            changes.insert(id);
            state.dirty = false;
        }
        pending = deferred;
        nextDrain = now + 100;
        return !changes.empty();
    }
}
