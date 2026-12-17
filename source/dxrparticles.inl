// Mirror bounded streaming writes for buffers recognized on a previous
// particle draw. Reading the driver's write-combined allocation would stall it.
// Lock and Unlock may run on different threads. Never replace a live slot.
struct SpriteStream
{
    IDirect3DVertexBuffer9* buffer=nullptr;
    unsigned stamp=0, offset=0, bytes=0, capacity=0;
    void* destination=nullptr;
    alignas(16) uint8_t data[256*1024];
};
SpriteStream spriteStreams[4];
std::mutex spriteStreamMutex;
constexpr GUID spriteToken={0x49464764,0x765d,0x4091,{0x81,0xd3,0x0d,0x5a,0xe7,0xa0,0x95,0xb7}};
using SpriteLockFn=HRESULT(__stdcall*)(IDirect3DVertexBuffer9*,UINT,UINT,void**,DWORD);
using SpriteUnlockFn=HRESULT(__stdcall*)(IDirect3DVertexBuffer9*);
SpriteLockFn originalSpriteLock=nullptr;
SpriteUnlockFn originalSpriteUnlock=nullptr;

SpriteStream* FindSpriteStream(IDirect3DVertexBuffer9* buffer)
{
    for (auto& s:spriteStreams)
    {
        if (s.buffer!=buffer) continue;
        DWORD size=sizeof(unsigned);
        unsigned token=0;
        if (SUCCEEDED(buffer->GetPrivateData(spriteToken,&token,&size)) && token==s.stamp) return &s;
    }
    return nullptr;
}

HRESULT __stdcall LockSpriteStream(IDirect3DVertexBuffer9* buffer,UINT offset,UINT bytes,void** ptr,DWORD flags)
{
    HRESULT hr=originalSpriteLock(buffer,offset,bytes,ptr,flags);
    if (FAILED(hr)) return hr;
    std::lock_guard lock(spriteStreamMutex);
    if (auto* s=FindSpriteStream(buffer))
    {
        s->bytes=0;
        if (!offset && !bytes && (flags&D3DLOCK_DISCARD)) bytes=s->capacity;
        if (reflectionsEnabled.load(std::memory_order_relaxed) && bytes && bytes<=sizeof(s->data) &&
            (flags&(D3DLOCK_DISCARD|D3DLOCK_NOOVERWRITE)) && !(flags&D3DLOCK_READONLY))
        {
            s->destination=*ptr;
            s->bytes=bytes;
            s->offset=offset;
            *ptr=s->data;
        }
    }
    return hr;
}

HRESULT __stdcall UnlockSpriteStream(IDirect3DVertexBuffer9* buffer)
{
    {
        std::lock_guard lock(spriteStreamMutex);
        for (auto& s:spriteStreams)
            if (s.buffer==buffer && s.destination)
            {
                std::memcpy(s.destination,s.data,s.bytes);
                s.destination=nullptr;
            }
    }
    return originalSpriteUnlock(buffer);
}

void ObserveBufferedSprites(IDirect3DDevice9* device, INT base, UINT first, UINT vertices, UINT triangles)
{
    if (!reflectionsEnabled.load(std::memory_order_relaxed) || triangles<2 || triangles>65536 ||
        (triangles&1) || (vertices!=triangles*2 && vertices!=triangles*3)) return;
    const auto* target=RenderSkip::CurrentTarget();
    if (!target || std::strcmp(target,"FullScreenCopy")!=0) return;
    auto* real=RageDirect3DDevice9::RealDevice(device);
    IDirect3DVertexShader9* vs=nullptr;
    if (!real || FAILED(real->GetVertexShader(&vs)) || !vs) return;
    const auto id=DrawCapture::ShaderNumber(vs,false);
    vs->Release();
    if (!IsSpriteShader(id)) return;
    IDirect3DVertexBuffer9* buffer=nullptr;
    UINT offset=0,stride=0;
    if (FAILED(real->GetStreamSource(0,&buffer,&offset,&stride)) || !buffer) return;
    static auto table=*reinterpret_cast<void***>(buffer);
    if (*reinterpret_cast<void***>(buffer)==table && stride>=28 && stride<=256)
    {
        std::unique_lock lock(spriteStreamMutex);
        if (auto* s=FindSpriteStream(buffer))
        {
            const int64_t start=int64_t(offset)+(int64_t(base)+first)*stride-s->offset;
            if (!s->destination && start>=0 && start+int64_t(vertices)*stride<=s->bytes)
            {
                static thread_local std::vector<uint8_t> batch;
                batch.assign(s->data+start,s->data+start+vertices*stride);
                lock.unlock();
                ObserveSprites(device,D3DPT_TRIANGLELIST,0,vertices,triangles,nullptr,D3DFMT_UNKNOWN,batch.data(),stride);
            }
        }
        else
        {
            D3DVERTEXBUFFER_DESC desc{};
            if (SUCCEEDED(buffer->GetDesc(&desc)) && (desc.Usage&D3DUSAGE_DYNAMIC) && (desc.Usage&D3DUSAGE_WRITEONLY))
            {
                static unsigned serial=0;
                for (auto& s:spriteStreams)
                {
                    if (s.destination || (s.buffer && s.buffer!=buffer && &s!=&spriteStreams[serial%4])) continue;
                    unsigned token=++serial;
                    if (FAILED(buffer->SetPrivateData(spriteToken,&token,sizeof(token),0))) break;
                    s.stamp=token;
                    s.capacity=desc.Size;
                    s.buffer=buffer;
                    s.bytes=0;
                    if (!originalSpriteLock)
                    {
                        // IDirect3DResource9 ends at GetType (slot 10). Install
                        // Unlock first so every redirected Lock can be flushed.
                        constexpr int lockSlot = 11, unlockSlot = 12;
                        PatchVTable(table, unlockSlot, originalSpriteUnlock, &UnlockSpriteStream);
                        PatchVTable(table, lockSlot, originalSpriteLock, &LockSpriteStream);
                    }
                    break;
                }
            }
        }
    }
    buffer->Release();
}
