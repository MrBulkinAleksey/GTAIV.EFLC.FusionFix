module;

#include <common.hxx>

export module screenquad;

// A pretransformed quad over a rectangle of the render target, for the fullscreen passes. The vertices sit half a
// pixel up and left of the pixel edges, where D3D9 puts the texel centres, so UV 0..1 maps texel for pixel.
export struct ScreenVertex
{
    float x, y, z, rhw;
    float u, v;
};

export constexpr DWORD kScreenVertexFVF = D3DFVF_XYZRHW | D3DFVF_TEX1;

export struct ScreenQuad
{
    ScreenVertex vertices[4];

    // A width x height rectangle with its top left at (x, y), in pixels
    static ScreenQuad Rect(float x, float y, float width, float height, float z = 0.0f)
    {
        return { {
            { x - 0.5f,         y - 0.5f,          z, 1.0f, 0.0f, 0.0f },
            { x - 0.5f,         y + height - 0.5f, z, 1.0f, 0.0f, 1.0f },
            { x + width - 0.5f, y - 0.5f,          z, 1.0f, 1.0f, 0.0f },
            { x + width - 0.5f, y + height - 0.5f, z, 1.0f, 1.0f, 1.0f },
        } };
    }

    static ScreenQuad Full(float width, float height)
    {
        return Rect(0.0f, 0.0f, width, height);
    }

    // DrawPrimitiveUP leaves stream 0 unbound: whoever draws from it next needs it put back (SavedVertexInput).
    HRESULT Draw(IDirect3DDevice9* device) const
    {
        return device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, vertices, sizeof(ScreenVertex));
    }
};

// The vertex declaration, the FVF and stream 0, saved on construction and put back on destruction
export class SavedVertexInput
{
public:
    explicit SavedVertexInput(IDirect3DDevice9* device) : device(device)
    {
        // A non-zero FVF already describes the declaration to restore.
        if (FAILED(device->GetFVF(&fvf))) fvf = 0;
        savedDeclaration = fvf || SUCCEEDED(device->GetVertexDeclaration(&declaration));
        savedStream = SUCCEEDED(device->GetStreamSource(0, &stream, &offset, &stride));
    }

    ~SavedVertexInput()
    {
        if (fvf)
            device->SetFVF(fvf);
        else if (savedDeclaration)
            device->SetVertexDeclaration(declaration);
        if (savedStream) device->SetStreamSource(0, stream, offset, stride);
        if (declaration)
            declaration->Release();
        if (stream)
            stream->Release();
    }

    explicit operator bool() const { return savedDeclaration && savedStream; }
    SavedVertexInput(const SavedVertexInput&) = delete;
    SavedVertexInput& operator=(const SavedVertexInput&) = delete;

private:
    IDirect3DDevice9* device;
    IDirect3DVertexDeclaration9* declaration = nullptr;
    IDirect3DVertexBuffer9* stream = nullptr;
    UINT offset = 0, stride = 0;
    DWORD fvf = 0;
    bool savedDeclaration = false, savedStream = false;
};

// Temporary instancing uses stream 1 for instance records and changes both
// stream frequencies. The original draw can itself be instanced.
export class InstanceStream
{
public:
    InstanceStream(IDirect3DDevice9* device, IDirect3DVertexBuffer9* buffer, UINT offset, UINT stride, UINT count)
        : device(device)
    {
        if (!buffer || !count || FAILED(device->GetStreamSourceFreq(0, &frequency0)) ||
            FAILED(device->GetStreamSourceFreq(1, &frequency1)) ||
            FAILED(device->GetStreamSource(1, &previous, &oldOffset, &oldStride))) return;
        saved = true;
        ready = SUCCEEDED(device->SetStreamSource(1, buffer, offset, stride)) &&
            SUCCEEDED(device->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | count)) &&
            SUCCEEDED(device->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u));
    }

    ~InstanceStream()
    {
        if (saved)
        {
            device->SetStreamSourceFreq(0, frequency0);
            device->SetStreamSourceFreq(1, frequency1);
            device->SetStreamSource(1, previous, oldOffset, oldStride);
        }
        if (previous) previous->Release();
    }

    explicit operator bool() const { return ready; }
    InstanceStream(const InstanceStream&) = delete;
    InstanceStream& operator=(const InstanceStream&) = delete;

private:
    IDirect3DDevice9* device;
    IDirect3DVertexBuffer9* previous = nullptr;
    UINT frequency0 = 0, frequency1 = 0, oldOffset = 0, oldStride = 0;
    bool saved = false, ready = false;
};

// A pass inserted into a game draw can inherit several colour targets and
// a smaller depth surface. SetRenderTarget also resets viewport and scissor.
export class SavedFrameTargets
{
public:
    explicit SavedFrameTargets(IDirect3DDevice9* device) : device(device)
    {
        for (DWORD i = 0; i < 4; ++i)
        {
            const HRESULT result = device->GetRenderTarget(i, &targets[i]);
            saved[i] = SUCCEEDED(result) || (i && result == D3DERR_NOTFOUND);
        }
        const HRESULT result = device->GetDepthStencilSurface(&depth);
        savedDepth = SUCCEEDED(result) || result == D3DERR_NOTFOUND;
        savedViewport = SUCCEEDED(device->GetViewport(&viewport));
        savedScissor = SUCCEEDED(device->GetScissorRect(&scissor));
    }

    explicit operator bool() const
    {
        return device && targets[0] && saved[0] && saved[1] && saved[2] && saved[3] &&
            savedViewport && savedScissor && savedDepth;
    }

    IDirect3DSurface9* Primary() const { return device ? targets[0] : nullptr; }
    IDirect3DSurface9* Depth() const { return device ? depth : nullptr; }
    const D3DVIEWPORT9& Viewport() const { return viewport; }

    bool DetachSecondary(bool keepDepth = false)
    {
        if (!*this)
        {
            Discard();
            return false;
        }
        for (DWORD i = 1; i < 4; ++i)
            if (targets[i] && FAILED(device->SetRenderTarget(i, nullptr))) return false;
        return keepDepth || !depth || SUCCEEDED(device->SetDepthStencilSurface(nullptr));
    }

    // Redirect a game draw to a matching color surface while retaining
    // its depth test and the exact viewport and scissor it would have used.
    bool RedirectPrimary(IDirect3DSurface9* target)
    {
        return target && DetachSecondary(true) && SUCCEEDED(device->SetRenderTarget(0, target)) &&
            SUCCEEDED(device->SetViewport(&viewport)) && SUCCEEDED(device->SetScissorRect(&scissor));
    }

    // A failed preflight has not touched the device. Rebinding just
    // target zero would reset a viewport we may have failed to capture.
    void Discard()
    {
        if (!device) return;
        for (auto* target : targets)
            if (target) target->Release();
        if (depth) depth->Release();
        device = nullptr;
    }

    bool Restore(IDirect3DSurface9* newPrimary = nullptr)
    {
        if (!device) return true;
        bool ok = true;
        for (DWORD i = 0; i < 4; ++i)
        {
            auto* target = !i && newPrimary ? newPrimary : targets[i];
            if (saved[i] && (i || target) && FAILED(device->SetRenderTarget(i, target))) ok = false;
        }
        if (savedDepth && FAILED(device->SetDepthStencilSurface(depth))) ok = false;
        if (savedViewport && FAILED(device->SetViewport(&viewport))) ok = false;
        if (savedScissor && FAILED(device->SetScissorRect(&scissor))) ok = false;
        Discard();
        return ok;
    }

    ~SavedFrameTargets() { Restore(); }
    SavedFrameTargets(const SavedFrameTargets&) = delete;
    SavedFrameTargets& operator=(const SavedFrameTargets&) = delete;

private:
    IDirect3DDevice9* device;
    IDirect3DSurface9* targets[4]{};
    IDirect3DSurface9* depth = nullptr;
    D3DVIEWPORT9 viewport{};
    RECT scissor{};
    bool saved[4]{}, savedDepth{}, savedViewport{}, savedScissor{};
};
