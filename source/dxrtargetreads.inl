// Render-thread D3D9 staging for small animated screens. Never keep a source
// surface alive across frames. The private token distinguishes reused pointers.
namespace TargetReads
{
    enum class Result { Ready, Pending, Unsupported };
    struct Slot
    {
        IDirect3DSurface9* staging = nullptr;
        IDirect3DQuery9* complete = nullptr;
        D3DSURFACE_DESC desc{};
        uintptr_t source = 0;
        uint64_t issued = 0;
        uint32_t token = 0, revision = 0, polled = 0, consumed = 0;
        bool pending = false;

        void Reset()
        {
            TextureWrites::Forget(source);
            if (complete) complete->Release();
            if (staging) staging->Release();
            *this = {};
        }
    };
    Slot slots[4]{};
    uint32_t nextToken = 0, submitted = 0, consumed = 0, fallback = 0;
    struct Cleanup
    {
        ~Cleanup() { Reset(); }
    } cleanup;

    void Reset()
    {
        for (auto& s : slots) s.Reset();
    }

    Result Read(IDirect3DTexture9* texture, const D3DSURFACE_DESC& desc,
        uint32_t outW, uint32_t outH, uint8_t* pixels, bool lens, uint64_t now, bool display)
    {
        static constexpr GUID identity{0x5fa6ab2c,0xa9d2,0x4bd4,{0xb7,0xf5,0xa3,0xbe,0x7d,0xac,0x03,0x81}};
        DWORD token = 0, bytes = sizeof(token);
        if (FAILED(texture->GetPrivateData(identity,&token,&bytes)) || !token)
        {
            token = ++nextToken;
            if (!token || FAILED(texture->SetPrivateData(identity,&token,sizeof(token),0))) return Result::Unsupported;
        }
        const auto id = reinterpret_cast<uintptr_t>(texture);
        const uint32_t frame = link.shared->FrameSerial;
        Slot* free = nullptr;
        for (auto& s : slots)
        {
            const bool match = s.source == id && s.token == token;
            if (s.pending && now-s.issued > 1000)
            {
                s.Reset();
                if (match) return Result::Unsupported;
            }
            if (s.pending && s.polled != frame)
            {
                s.polled = frame;
                const HRESULT hr = s.complete->GetData(nullptr,0,0);
                if (FAILED(hr))
                {
                    s.Reset();
                    if (match) return Result::Unsupported;
                }
                else if (hr == S_OK) s.pending = false;
            }
            if (match && s.staging && (s.pending || s.consumed == frame || (!s.consumed && now-s.issued < 250)))
            {
                if (s.pending) return Result::Pending;
                D3DLOCKED_RECT lock{};
                const auto hr = s.staging->LockRect(&lock,nullptr,D3DLOCK_READONLY|D3DLOCK_DONOTWAIT);
                if (hr == D3DERR_WASSTILLDRAWING) return Result::Pending;
                if (FAILED(hr)) { s.Reset(); return Result::Unsupported; }
                bool ok = lock.pBits && lock.Pitch >= int(desc.Width*4);
                if (ok && display)
                {
                    // The screen writes depth even where the video is black.
                    // Copy entire rows, respecting the staging surface pitch.
                    ok = outW==desc.Width && outH==desc.Height;
                    for (uint32_t y=0;ok && y<outH;++y)
                    {
                        auto* row = pixels+size_t(y)*outW*4;
                        ok = Copy(row,reinterpret_cast<uintptr_t>(lock.pBits)+size_t(y)*lock.Pitch,outW*4);
                        if (ok) GtaIV::ScriptDisplay::ConvertRow(row,outW);
                    }
                }
                else if (ok)
                    ok = DecodeRawPixels(static_cast<const uint8_t*>(lock.pBits),uint32_t(lock.Pitch),desc.Width,
                        desc.Height,uint32_t(desc.Format),outW,outH,pixels,lens);
                s.staging->UnlockRect();
                if (!ok) { s.Reset(); return Result::Unsupported; }
                if (!s.consumed)
                {
                    ++consumed;
                    // A second write might have been drained during the copy.
                    if (s.revision != TextureWrites::Revision(id)) TextureWrites::Written(texture);
                }
                s.consumed = frame;
                return Result::Ready;
            }
            // Reserve a completed copy for its consumer, including all tiers
            // in the frame that takes it. Expire jobs for vanished surfaces.
            if (s.pending || (s.staging && (!s.consumed || s.consumed == frame) && now-s.issued < 250)) continue;
            if (match) free = &s;
            else if (!free || (free->source != id && s.issued < free->issued)) free = &s;
        }
        if (!free) return Result::Pending;
        auto& s = *free;
        if (s.desc.Width != desc.Width || s.desc.Height != desc.Height || s.desc.Format != desc.Format) s.Reset();
        IDirect3DDevice9* device = nullptr;
        IDirect3DSurface9* source = nullptr;
        if (FAILED(texture->GetDevice(&device)) || !device) return Result::Unsupported;
        if (s.source != id)
        {
            TextureWrites::Forget(s.source);
            TextureWrites::Watch(id);
            s.source = id;
        }
        s.revision = TextureWrites::Revision(id);
        const bool ok = (s.complete || (SUCCEEDED(device->CreateQuery(D3DQUERYTYPE_EVENT,&s.complete)) && s.complete)) &&
            (s.staging || (SUCCEEDED(device->CreateRenderTarget(desc.Width,desc.Height,desc.Format,
                D3DMULTISAMPLE_NONE,0,TRUE,&s.staging,nullptr)) && s.staging)) &&
            SUCCEEDED(texture->GetSurfaceLevel(0,&source)) && source &&
            RenderSkip::CopyReadback(device,source,s.staging) && SUCCEEDED(s.complete->Issue(D3DISSUE_END));
        if (source) source->Release();
        device->Release();
        if (!ok) { s.Reset(); return Result::Unsupported; }
        s.desc = desc;
        s.token = token;
        s.polled = frame; // Never poll a query in the frame that issued it.
        s.issued = now;
        s.consumed = 0;
        s.pending = true;
        ++submitted;
        return Result::Pending;
    }
}
