// Included in FrameCapture. Copy just one texel before and after each observed draw.
// Queue the copies in small same-format targets and wait only once per format, at
// the end of the frame. Never replay a draw or change its depth/blend state.
namespace Inspector
{
    constexpr UINT side = 256;
    struct Atlas
    {
        IDirect3DSurface9* gpu = nullptr;
        IDirect3DSurface9* cpu = nullptr;
        D3DLOCKED_RECT lock{};
        UINT used = 0;
        bool attempted = false;
        ~Atlas()
        {
            if (cpu && lock.pBits) cpu->UnlockRect();
            if (cpu) cpu->Release();
            if (gpu) gpu->Release();
        }
    };
    struct Pixel
    {
        Atlas* atlas = nullptr;
        D3DFORMAT format = D3DFMT_UNKNOWN;
        UINT index = 0;
        LONG x = 0, y = 0;

        bool Read(float (&out)[4]) const
        {
            if (!atlas || !atlas->lock.pBits) return false;
            const auto* row = static_cast<const uint8_t*>(atlas->lock.pBits) + (index / side) * atlas->lock.Pitch;
            return DrawCapture::Decode(format, row + (index % side) * DrawCapture::BytesPerPixel(format), out);
        }
    };
    struct Draw
    {
        Pixel before, after;
        uint32_t number = 0, hash = 0, ps = 0, vs = 0;
        const char* pass;
        const char* kind;
        uint16_t model = UINT16_MAX;
        bool placed = false;
        float position[3]{};
        DWORD blend = 0, src = 0, dst = 0, test = 0, ref = 0, func = 0, write = 0;
    };
    static std::map<D3DFORMAT, Atlas> atlases;
    static std::vector<Draw> history;
    static IDirect3DSurface9* pending = nullptr;
    static IDirect3DDevice9* device = nullptr;
    static Pixel buffers[4];
    static bool sampled = false;
    static uint32_t failed = 0, omitted = 0;
    static constexpr const char* names[] = { "_DEFERRED_GBUFFER_0_", "_DEFERRED_GBUFFER_1_", "_DEFERRED_GBUFFER_2_", "_STENCIL_BUFFER_" };

    static void Clear()
    {
        RenderSkip::pAfterDraw = nullptr;
        if (pending) pending->Release();
        pending = nullptr;
        device = nullptr;
        atlases.clear();
        history.clear();
        for (auto& pixel : buffers) pixel = {};
        sampled = false;
        failed = omitted = 0;
    }

    static Pixel CopyPixel(IDirect3DSurface9* source)
    {
        D3DSURFACE_DESC d{};
        if (!source || FAILED(source->GetDesc(&d)) || !d.Width || !d.Height || d.MultiSampleType != D3DMULTISAMPLE_NONE)
            return {};
        auto& a = atlases[d.Format];
        if (!a.attempted)
        {
            a.attempted = true;
            device->CreateRenderTarget(side, side, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &a.gpu, nullptr);
        }
        if (!a.gpu || a.used >= side * side) return {};
        const auto& p = options.probes.front();
        const LONG x = LONG((std::min)(UINT(p.x * d.Width), d.Width - 1));
        const LONG y = LONG((std::min)(UINT(p.y * d.Height), d.Height - 1));
        const LONG u = LONG(a.used % side), v = LONG(a.used / side);
        const RECT from{x, y, x + 1, y + 1}, to{u, v, u + 1, v + 1};
        if (FAILED(device->StretchRect(source, &from, a.gpu, &to, D3DTEXF_NONE))) return {};
        return { &a, d.Format, a.used++, x, y };
    }

    static void After(HRESULT result)
    {
        auto& item = history.back();
        if (SUCCEEDED(result)) item.after = CopyPixel(pending);
        pending->Release();
        pending = nullptr;
    }

    static void Observe(IDirect3DDevice9* real)
    {
        device = real;
        // The game's target lock can span several FusionFix passes. Check the actual
        // binding too, including grass drawn after the G-buffer lock was released.
        IDirect3DSurface9* surface = nullptr;
        if (FAILED(real->GetRenderTarget(0, &surface)) || !surface) { ++failed; return; }
        IDirect3DTexture9* bound = nullptr;
        surface->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&bound));
        const auto isTarget = [&](const char* name) {
            auto* rt = rage::grcTextureFactoryPC::GetRTByName(name);
            if (bound && rt && rt->mD3DTexture) return bound == rt->mD3DTexture;
            const auto* target = RenderSkip::CurrentTarget();
            return target && !std::strcmp(target, name);
        };
        const bool deferred = isTarget(names[0]);
        const bool forward = isTarget("FullScreenCopy");
        if (bound) bound->Release();
        const auto& r = PostFxResources;
        IDirect3DPixelShader9* ps = nullptr;
        real->GetPixelShader(&ps);
        const auto number = DrawCapture::ShaderNumber(ps, true);
        if (ps) ps->Release();
        // FusionShaders b528be52: deferred_lightingPS1 and PS2 carry tags 6 and 7.
        bool sun = number == 6 || number == 7;
        if (sun && !r.bMaterialIdBound)
        {
            // With the extra light-volume inputs disabled, identify the main view by s0.
            IDirect3DBaseTexture9* diffuse = nullptr;
            real->GetTexture(0, &diffuse);
            auto* rt = rage::grcTextureFactoryPC::GetRTByName(names[0]);
            sun = diffuse && rt && diffuse == rt->mD3DTexture;
            if (diffuse) diffuse->Release();
        }
        if ((sun || r.bMaterialIdBound) && !sampled)
        {
            sampled = true;
            for (size_t i = 0; i < std::size(names); ++i)
            {
                auto* rt = rage::grcTextureFactoryPC::GetRTByName(names[i]);
                IDirect3DSurface9* input = nullptr;
                if (rt && rt->mD3DTexture && SUCCEEDED(rt->mD3DTexture->GetSurfaceLevel(0, &input)) && input)
                {
                    buffers[i] = CopyPixel(input);
                    input->Release();
                }
            }
        }
        if (!sun && !deferred && !forward) { surface->Release(); return; }
        if (history.size() >= 24000) { ++omitted; surface->Release(); return; }
        if (sun)
        {
            IDirect3DBaseTexture9* noise = nullptr;
            real->GetTexture(12, &noise);
            IDirect3DBaseTexture9* material = nullptr;
            real->GetTexture(6, &material);
            auto* idTarget = rage::grcTextureFactoryPC::GetRTByName(names[3]);
            summary += std::format("sun #{} s6 matches material IDs {}\n", draws,
                material && idTarget && material == idTarget->mD3DTexture);
            if (material) material->Release();
            float constants[12]{};
            if (SUCCEEDED(real->GetPixelShaderConstantF(197, constants, 3)))
                summary += std::format("sun #{} cloud strength {:.3f}, forced cover {:.3f}, s12 matches noise {}\n",
                    draws, constants[1], constants[8], noise && noise == r.CloudNoiseTexture);
            if (noise) noise->Release();
        }
        const auto pixel = CopyPixel(surface);
        if (!pixel.atlas) { ++failed; surface->Release(); return; }
        auto& d = history.emplace_back();
        d.before = pixel;
        d.number = draws;
        d.pass = sun ? "sun" : deferred ? "deferred" : "FullScreenCopy";
        d.kind = inEntity ? kKindNames[1 + std::min<size_t>(size_t(currentKind), 4)] : "none";
        const float* pos = nullptr;
        if (inEntity && EntityClass::CurrentModel(d.model, pos))
        {
            if (auto info = EntityClass::ModelInfo(d.model))
                d.hash = *reinterpret_cast<const uint32_t*>(info + 0x3c);
            if (pos)
            {
                std::copy_n(pos, 3, d.position);
                d.placed = true;
            }
        }
        d.ps = number;
        IDirect3DVertexShader9* vs = nullptr;
        real->GetVertexShader(&vs);
        d.vs = DrawCapture::ShaderNumber(vs, false);
        if (vs) vs->Release();
        real->GetRenderState(D3DRS_ALPHABLENDENABLE, &d.blend);
        real->GetRenderState(D3DRS_SRCBLEND, &d.src);
        real->GetRenderState(D3DRS_DESTBLEND, &d.dst);
        real->GetRenderState(D3DRS_ALPHATESTENABLE, &d.test);
        real->GetRenderState(D3DRS_ALPHAREF, &d.ref);
        real->GetRenderState(D3DRS_ALPHAFUNC, &d.func);
        real->GetRenderState(D3DRS_ZWRITEENABLE, &d.write);
        pending = surface;
        RenderSkip::pAfterDraw = After;
    }

    static std::string Value(const float (&v)[4])
    {
        return std::format("({:.5g} {:.5g} {:.5g} {:.5g})", v[0], v[1], v[2], v[3]);
    }

    static void Finish(IDirect3DDevice9* real)
    {
        for (auto& [format, a] : atlases)
        {
            if (!a.used) continue;
            if (FAILED(real->CreateOffscreenPlainSurface(side, side, format, D3DPOOL_SYSTEMMEM, &a.cpu, nullptr)) ||
                !a.cpu || FAILED(real->GetRenderTargetData(a.gpu, a.cpu)) || FAILED(a.cpu->LockRect(&a.lock, nullptr, D3DLOCK_READONLY)))
            {
                a.lock = {};
                summary += std::format("readback unavailable for format {}\n", int(format));
            }
        }
        for (size_t i = 0; i < std::size(names); ++i)
        {
            float v[4];
            const auto& p = buffers[i];
            if (!p.Read(v)) { summary += std::format("{} unavailable\n", names[i]); continue; }
            summary += std::format("{} [{},{}] {}", names[i], p.x, p.y, Value(v));
            if (i == 3 && v[0] >= 0 && v[0] <= 1)
            {
                const auto id = unsigned(v[0] * 255.0f + 0.5f);
                summary += std::format(" material {} category {} raw*255 {:.4f}", id, id & 7, v[0] * 255.0f);
            }
            summary += "\n";
        }
        uint32_t sunDraws = 0, sunChanges = 0;
        for (const auto& d : history)
        {
            float a[4], b[4];
            if (!d.before.Read(a) || !d.after.Read(b)) { ++failed; continue; }
            const bool sun = !std::strcmp(d.pass, "sun");
            if (sun) ++sunDraws;
            if (std::memcmp(a, b, sizeof(a)) == 0) continue;
            if (sun) ++sunChanges;
            ++matches;
            if (matches > 128) continue;
            summary += std::format("#{} {} [{},{}] {} ", d.number, d.pass, d.before.x, d.before.y, d.kind);
            if (d.hash)
            {
                auto name = LoadedModelName(d.hash);
                summary += std::format("model {} 0x{:08X} {} ", d.model, d.hash, name.empty() ? "?" : name);
                inspectedModels[d.model] = d.hash;
            }
            if (d.placed)
                summary += std::format("at {:.3f} {:.3f} {:.3f} ", d.position[0], d.position[1], d.position[2]);
            summary += std::format("ps {:X} vs {:X} blend {} {}/{} atest {} func {} ref {} zwrite {} {} -> {}\n",
                d.ps, d.vs, d.blend, d.src, d.dst, d.test, d.func, d.ref, d.write, Value(a), Value(b));
            if (d.placed) summary += "  " + InspectRayPlacement(d.model, d.position) + "\n";
        }
        summary += std::format("draw pairs {} changed {} failed {} omitted {} sun changed {}/{}\n",
            history.size(), matches, failed, omitted, sunChanges, sunDraws);
        if (!sampled) summary += "No main lighting inputs observed.\n";
        if (!sunDraws) summary += "No readable tagged sun draw.\n";
        if (failed || omitted) summary += "Incomplete pixel history.\n";
        if (matches > 128) summary += "Showing first 128 changes only.\n";
        Clear();
    }
}
