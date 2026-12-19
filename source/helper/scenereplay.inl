// Standalone client of the scene and camera APIs. Included in main.cpp after Device.
namespace SceneReplay
{
    namespace RS = RenderScene;
    using RS::Archive::Require;
    using File = std::unique_ptr<std::FILE,decltype(&std::fclose)>;
    using Path = std::filesystem::path;
    using Camera = RS::DX12::Renderer<1>;

    File Open(const Path& path, const wchar_t* mode)
    {
        File f(_wfopen(path.c_str(),mode),&std::fclose);
        Require(bool(f),"could not open file");
        return f;
    }

    void Inspect(RS::Archive::Reader& reader, RS::Packet& packet, const Path& output)
    {
        auto file = Open(output,L"wbx");
        std::unordered_set<uint64_t> meshes, textures;
        std::fprintf(file.get(),"protocol %u frames %u\n",reader.ProtocolVersion(),reader.Count());
        for (uint32_t i=0; i<reader.Count(); ++i)
        {
            auto r = reader.Next(packet);
            std::fprintf(file.get(),"frame %u %ux%u source %u instances %u moving %u lights %u geometry %u textures %u\n",
                i+1,r.width,r.height,packet.Frame.FrameIndex,packet.InstanceCount,packet.DynamicCount,
                packet.Frame.LightCount,r.geometry,r.textures);
            std::fprintf(file.get(),"billboards %u horizon %u vertices %u indices %u\n",
                packet.BillboardCount,packet.FarHorizonSerial,packet.FarVertexCount,packet.FarIndexCount);
            unsigned triangles = 0, surfaces = 0, rotated = 0, tested = 0, textured = 0;
            for (uint32_t j = 0; j < packet.BillboardCount; ++j)
            {
                const auto& b = packet.Billboards[j];
                triangles += (b.Flags & RS::BillboardFlags::Triangle) != 0;
                surfaces += (b.Flags & RS::BillboardFlags::SurfaceLighting) != 0;
                rotated += b.Rotation != 0.f;
                tested += ((b.Flags >> RS::BillboardFlags::TestShift) & 7u) != 0;
                textured += b.TextureSlot != 0;
            }
            std::fprintf(file.get(),"effects triangles %u surfaces %u rotated %u alpha-tested %u textured %u\n",
                triangles,surfaces,rotated,tested,textured);
            auto reportWater = [&](const char* name, const auto& grid)
            {
                unsigned wet = 0, dry = 0;
                for (auto code : grid.cells)
                {
                    wet += code && code <= grid.count;
                    dry += code == 255;
                }
                std::fprintf(file.get(),"%s levels %u wet cells %u dry cells %u\n",name,grid.count,wet,dry);
            };
            reportWater("water",packet.WaterMap);
            reportWater("near water",packet.NearWaterMap);
            const auto& f = packet.Frame;
            const auto groups = DxrReflections::SpriteGroups::Build(f.Fx);
            unsigned activeGroups = 0;
            for (const auto& words : groups.masks)
                activeGroups += (words[0] | words[1]) != 0;
            std::fprintf(file.get(),"reflection sprites %u local %u distant %u groups\n",
                f.Fx.Particles,f.Fx.Distant,activeGroups);
            std::fprintf(file.get(),"eye %.4f %.4f %.4f sun %.4f %.4f %.4f intensity %.4f ambient %.4f fog %.6f\n",
                f.EyePosition[0],f.EyePosition[1],f.EyePosition[2],f.SunDirection[0],f.SunDirection[1],
                f.SunDirection[2],f.SunIntensity,f.AmbientScale,f.FogDensity);
            uint32_t volumes = 0, shadowedFills = 0;
            for (uint32_t j=0; j<f.LightCount; ++j)
            {
                const auto flags = f.Lights[j].Flags;
                volumes += RS::LightFlags::VolumeGain(flags) > 0.f;
                shadowedFills += (flags & RS::LightFlags::OccludeFill) != 0;
            }
            std::fprintf(file.get(),"bands %u volume profiles %u occluded fills %u ground %.3f precipitation %.3f\n",
                f.EmissionBandCount,volumes,shadowedFills,f.Fx.Rain[0],f.Fx.Rain[3]);
            unsigned footprints = 0;
            for (uint32_t j=0; j<packet.DynamicCount; ++j)
            {
                const auto contact = packet.Instances[j].Contact;
                footprints += (contact & RS::WaterContact::KindMask) == RS::WaterContact::Hull && (contact >> 8);
            }
            std::fprintf(file.get(),"instances with wake dimensions %u\n",footprints);
            if (!r.changed) continue;
            if (r.motionOnly && r.textures)
                std::fprintf(file.get(),"texture delta bytes %u pose bytes %u\n",r.textures,r.geometry);
            for (size_t pos=0; pos<packet.TextureBytes;)
            {
                RS::TextureRecord t;
                std::memcpy(&t,packet.TextureData+pos,sizeof(t));
                pos += sizeof(t);
                const auto size = size_t(RS::TexturePayloadBytes(t));
                auto hash = RS::TextureKey(t,std::as_bytes(std::span(packet.TextureData+pos,size)));
                if (textures.insert(hash).second)
                    std::fprintf(file.get(),"texture %016llx %u %u slot %u %s\n",
                        static_cast<unsigned long long>(hash),t.Width,t.Height,t.Slot,(t.Flags & 1) ? "sRGB" : "linear");
                pos += size;
            }
            uint32_t weighted = 0, scaled = 0, swizzled = 0;
            for (uint32_t j=0; j<packet.InstanceCount; ++j)
            {
                const auto& item = packet.Instances[j];
                namespace S = RS::SurfaceFlags;
                if (!(item.Flags & RS::InstanceFlags::Emissive) &&
                    !(item.Surface & (S::LodTransition | S::PbrMaps)))
                {
                    weighted += (item.MaterialSlots >> 16u) && (item.Surface & S::WeightedSpecular);
                    if (item.MaterialSlots & 65535u)
                    {
                        scaled += (item.Surface >> S::NormalScaleShift) != 0u;
                        swizzled += ((item.Surface >> S::NormalLayoutShift) & 7u) != 0u;
                    }
                }
                if (meshes.insert(item.Id).second)
                    std::fprintf(file.get(),"mesh %016llx slot %u flags %08x\n",
                        static_cast<unsigned long long>(item.Id),item.DiffuseTextureSlot,item.Flags);
            }
            std::fprintf(file.get(),"bound weighted specular %u scaled normals %u normal layouts %u\n",
                weighted,scaled,swizzled);
        }
        // The first appearance of a mesh can precede its texture uploads.
        meshes.clear();
        for (uint32_t j=0; j<packet.InstanceCount; ++j)
        {
            const auto& item = packet.Instances[j];
            if (!(item.Surface & RS::SurfaceFlags::Pbr) || !meshes.insert(item.Id).second) continue;
            const auto maps = (item.Surface & RS::SurfaceFlags::PbrMaps) ? item.MaterialSlots : 0u;
            std::fprintf(file.get(),"final material %016llx base %u normal %u roughMetal %u\n",
                static_cast<unsigned long long>(item.Id),item.DiffuseTextureSlot,maps & 65535u,maps >> 16);
        }
        Require(std::fflush(file.get())==0 && !std::ferror(file.get()),"scene report write failed");
    }

    RS::MaterialLibrary LoadOverrides(const Path& path)
    {
        RS::MaterialLibrary result;
        std::ifstream input(path);
        Require(input.is_open(),"cannot open material list");
        std::string line;
        while (std::getline(input,line))
        {
            std::istringstream row(line);
            std::string type;
            if (!(row>>type) || type.starts_with('#')) continue;
            uint64_t key;
            Require(bool(row>>std::hex>>key>>std::dec),"invalid material key");
            if (type=="surface")
            {
                float roughness,metallic,specular;
                Require((row>>roughness>>metallic>>specular) && result.SetSurface(key,roughness,metallic,specular),
                    "invalid PBR override");
            }
            else if (type=="coat")
            {
                float roughness,metallic,specular,film;
                Require((row>>roughness>>metallic>>specular>>film) &&
                    result.SetCoatedSurface(key,roughness,metallic,specular,film),"invalid coated surface");
            }
            else if (type=="texture")
            {
                uint32_t w,h;
                std::string name;
                Require((row>>w>>h>>name) && w && h && w<=512 && h<=512,"invalid texture override");
                auto pixels = Open(path.parent_path()/name,L"rb");
                std::vector<uint8_t> data(size_t(w)*h*4);
                Require(std::fread(data.data(),1,data.size(),pixels.get())==data.size() &&
                    std::fgetc(pixels.get())==EOF && !std::ferror(pixels.get()) &&
                    result.SetTexture(key,w,h,std::move(data)),"invalid RGBA8 file");
            }
            else throw std::runtime_error("unknown material directive");
        }
        Require(!input.bad(),"material list read failed");
        return result;
    }

    struct Settings
    {
        RS::ViewAdjustments view;
        float exposure = 0;
        RS::DX12::UpscalerBackend upscale = RS::DX12::UpscalerBackend::None;
        RS::DX12::QualityPreset quality = RS::DX12::QualityPreset::Quality;
        float sharpness = 0;
    };

    Settings LoadSettings(const Path& path)
    {
        Settings result;
        auto& v = result.view;
        std::ifstream input(path);
        Require(input.is_open(),"cannot open camera settings");
        std::string line;
        while (std::getline(input,line))
        {
            std::istringstream row(line);
            std::string type;
            if (!(row>>type) || type.starts_with('#')) continue;
            if (type=="camera") row>>v.right>>v.forward>>v.up>>v.yaw>>v.pitch;
            else if (type=="lighting") row>>v.sun>>v.azimuth>>v.ambient>>v.local>>v.fog;
            else if (type=="exposure") row>>result.exposure;
            else if (type=="upscale")
            {
                std::string backend, preset;
                row>>backend>>preset;
                if (backend=="off" || backend=="none") result.upscale = RS::DX12::UpscalerBackend::None;
                else if (backend=="auto") result.upscale = RS::DX12::UpscalerBackend::Auto;
                else if (backend=="fsr") result.upscale = RS::DX12::UpscalerBackend::FSR;
                else if (backend=="dlss") result.upscale = RS::DX12::UpscalerBackend::DLSS;
                else throw std::runtime_error("unknown upscale backend");
                if (preset=="native") result.quality = RS::DX12::QualityPreset::Native;
                else if (preset=="quality") result.quality = RS::DX12::QualityPreset::Quality;
                else if (preset=="balanced") result.quality = RS::DX12::QualityPreset::Balanced;
                else if (preset=="performance") result.quality = RS::DX12::QualityPreset::Performance;
                else if (preset=="ultra") result.quality = RS::DX12::QualityPreset::UltraPerformance;
                else throw std::runtime_error("unknown upscale quality");
                float sharp = 0;
                if (row>>sharp)
                {
                    Require(std::isfinite(sharp) && sharp>=0.f && sharp<=1.f,"invalid upscale sharpness");
                    result.sharpness = sharp;
                }
                else row.clear();
            }
            else throw std::runtime_error("unknown camera setting");
            std::string extra;
            Require(row && (!(row>>extra) || extra.starts_with('#')) && v.Valid() &&
                std::abs(result.exposure) <= 8,"invalid camera or lighting settings");
        }
        Require(!input.bad(),"camera settings read failed");
        return result;
    }

    void SelectDevice(Device& device, Camera& camera)
    {
        ComPtr<IDXGIFactory6> factory;
        Require(SUCCEEDED(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory))),"DXGI factory unavailable");
        for (UINT i=0; ; ++i)
        {
            ComPtr<IDXGIAdapter1> adapter;
            if (FAILED(factory->EnumAdapterByGpuPreference(i,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS(&adapter)))) break;
            DXGI_ADAPTER_DESC1 desc{};
            ComPtr<ID3D12Device> probe;
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                FAILED(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&probe))) ||
                FAILED(probe->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,&options,sizeof(options))) ||
                options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) continue;
            Require(device.Create(desc.AdapterLuid),"cannot initialize scene device");
            camera.SetAdapter(desc.VendorId,desc.DeviceId,RS::DX12::IsRadv(desc));
            Log("Scene replay GPU: %ls",desc.Description);
            return;
        }
        throw std::runtime_error("scene replay requires a DXR 1.1 adapter");
    }

    ComPtr<ID3D12Resource> Target(Device& device, UINT w, UINT h)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.DepthOrArraySize = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> result;
        Require(SUCCEEDED(device.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&result))),"scene target allocation failed");
        return result;
    }

    // Decode the positive finite half range. Invalid radiance has
    // the same black fallback in ordinary exports and reference averages.
    float LinearHalf(uint16_t bits)
    {
        if (bits>=0x7c00u) return 0.f;
        int e = int(bits>>10);
        return std::ldexp(float((bits&1023u)+(e ? 1024u : 0u)),e ? e-25 : -24);
    }

    struct ReferenceImage
    {
        std::vector<double> rgb;
        uint32_t count = 0;
        std::array<float,65536> linear{};
        ReferenceImage()
        {
            for (unsigned i=0;i<0x7c00u;++i) linear[i]=LinearHalf(uint16_t(i));
        }
    };

    void ReadTarget(Device& device, ID3D12Resource* target, ComPtr<ID3D12Resource>& buffer,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout,
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    {
        const auto d = target->GetDesc();
        UINT64 bytes = 0;
        device.device->GetCopyableFootprints(&d,0,1,0,&layout,nullptr,nullptr,&bytes);
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = bytes;
        b.Height = b.MipLevels = b.DepthOrArraySize = b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        if (!buffer || buffer->GetDesc().Width<bytes)
        {
            buffer.Reset();
            Require(SUCCEEDED(device.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&b,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&buffer))),"scene readback allocation failed");
        }
        auto* cmd = device.BeginImmediate();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = target;
        barrier.Transition.StateBefore = state;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = target;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = buffer.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = layout;
        cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        cmd->ResourceBarrier(1,&barrier);
        RequireGpu(device.SubmitImmediate(),"scene readback");
    }

    void Save(Device& device, ID3D12Resource* target, const Path& output, UINT view, float exposure,
        ReferenceImage* average = nullptr, uint32_t samples = 1)
    {
        const auto d = target->GetDesc();
        ComPtr<ID3D12Resource> buffer;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        ReadTarget(device,target,buffer,layout);
        const auto width = UINT(d.Width);
        BITMAPFILEHEADER header{};
        BITMAPINFOHEADER info{};
        header.bfType = 0x4d42;
        header.bfOffBits = sizeof(header)+sizeof(info);
        header.bfSize = header.bfOffBits+width*d.Height*4;
        info.biSize = sizeof(info);
        info.biWidth = LONG(width);
        info.biHeight = -LONG(d.Height);
        info.biPlanes = 1;
        info.biBitCount = 32;
        info.biCompression = BI_RGB;
        const float gain = std::exp2(exposure);
        auto encode = [&](float v) {
            if (view==15 || view>=21) v = gain*v/(1.f+gain*v);
            return uint8_t(std::lround(255.f*std::pow((std::min)(1.f,v),1.f/2.2f)));
        };
        const bool pfm = output.extension() == L".pfm";
        std::vector<uint8_t> lut;
        if (!average && !pfm)
        {
            lut.resize(65536);
            for (unsigned i=0;i<0x7c00u;++i) lut[i]=encode(LinearHalf(uint16_t(i)));
        }
        if (average) average->rgb.resize(size_t(width)*d.Height*3);
        std::vector<uint32_t> row(width);
        void* mapped = nullptr;
        Require(SUCCEEDED(buffer->Map(0,nullptr,&mapped)),"scene readback map failed");
        auto pixels = [&](UINT y) {
            return reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mapped)+layout.Offset+size_t(y)*layout.Footprint.RowPitch);
        };
        const D3D12_RANGE none{};
        if (average)
        {
            for (UINT y=0;y<d.Height;++y)
            {
                auto p = pixels(y);
                auto sum = average->rgb.data()+size_t(y)*width*3;
                for (UINT x=0;x<width;++x,p+=4,sum+=3)
                    for (unsigned k=0;k<3;++k) sum[k]+=average->linear[p[k]];
            }
            buffer->Unmap(0,&none);
            if (++average->count < samples) return;
        }
        auto file = Open(output,L"wbx");
        if (pfm)
        {
            // RGB float, little endian and bottom row first. No exposure,
            // display curve or eight-bit quantization.
            bool ok = std::fprintf(file.get(),"PF\n%u %u\n-1.0\n",width,d.Height) > 0;
            std::vector<float> scanline(size_t(width)*3);
            for (UINT y=d.Height; ok && y>0; --y)
            {
                if (average)
                {
                    const auto* sum = average->rgb.data()+size_t(y-1)*width*3;
                    for (size_t j=0; j<scanline.size(); ++j) scanline[j]=float(sum[j]/samples);
                }
                else
                {
                    const auto* srcRow = pixels(y-1);
                    for (UINT x=0; x<width; ++x)
                        for (UINT k=0; k<3; ++k) scanline[3*x+k]=LinearHalf(srcRow[4*x+k]);
                }
                ok = std::fwrite(scanline.data(),sizeof(float),scanline.size(),file.get()) == scanline.size();
            }
            if (!average) buffer->Unmap(0,&none);
            Require(ok && std::fflush(file.get())==0,"scene PFM write failed");
            return;
        }
        bool ok = std::fwrite(&header,sizeof(header),1,file.get())==1 && std::fwrite(&info,sizeof(info),1,file.get())==1;
        for (UINT y=0; ok && y<d.Height; ++y)
        {
            if (average)
            {
                auto sum = average->rgb.data()+size_t(y)*width*3;
                for (UINT x=0;x<width;++x,sum+=3)
                    row[x] = 0xff000000u | (uint32_t(encode(float(sum[0]/samples)))<<16) |
                        (uint32_t(encode(float(sum[1]/samples)))<<8) | encode(float(sum[2]/samples));
            }
            else
            {
                auto p = pixels(y);
                for (UINT x=0; x<width; ++x,p+=4)
                    row[x] = 0xff000000u | (uint32_t(lut[p[0]])<<16) | (uint32_t(lut[p[1]])<<8) | lut[p[2]];
            }
            ok = std::fwrite(row.data(),4,width,file.get())==width;
        }
        if (!average) buffer->Unmap(0,&none);
        Require(ok && std::fflush(file.get())==0,"scene image write failed");
    }

    uint32_t Number(const wchar_t* text)
    {
        wchar_t* end = nullptr;
        auto n = std::wcstoul(text,&end,10);
        Require(end!=text && !*end && n<=RS::Archive::MaxFrames,"invalid replay argument");
        return uint32_t(n);
    }

    UINT DiagnosticChannel(std::wstring_view name)
    {
        using namespace DxrReflections;
        if (name == L"sun-diffuse") return CameraSunDiffuse;
        if (name == L"sun-specular") return CameraSunSpecular;
        if (name == L"local") return CameraLocal;
        if (name == L"segment1") return CameraSegmentOne;
        if (name == L"segment2") return CameraSegmentTwo;
        if (name == L"segment3") return CameraSegmentThree;
        if (name == L"film") return CameraFilm;
        if (name == L"glass") return CameraGlass;
        if (name == L"medium") return CameraMedium;
        if (name == L"fill") return CameraFill;
        if (name == L"material") return CameraMaterial;
        if (name == L"validity") return CameraValidity;
        if (name == L"emitter-mis") return CameraEmitterMis;
        if (name == L"emitter-cosine") return CameraEmitterCosine;
        if (name == L"emitter-glossy") return CameraEmitterGlossy;
        throw std::runtime_error("unknown PT diagnostic channel");
    }

    struct Player
    {
        Device device;
        Camera camera;
        ComPtr<ID3D12Resource> target;
        ComPtr<ID3D12Resource> displayTarget;
        UINT diagnostic = 0;
        bool upscalerInitTried = false;
        RS::DX12::UpscalerBackend configuredBackend = RS::DX12::UpscalerBackend::None;
        uint32_t configuredRenderW = 0, configuredRenderH = 0;
        uint32_t configuredDisplayW = 0, configuredDisplayH = 0;

        ~Player()
        {
            device.Flush();
            camera.Release();
            if (device.fenceEvent) CloseHandle(device.fenceEvent);
        }

        ID3D12Resource* OutputTarget() const
        {
            if (diagnostic)
            {
                auto* image = camera.CameraDiagnostic();
                Require(image != nullptr,"missing camera diagnostic output");
                return image;
            }
            return displayTarget ? displayTarget.Get() : target.Get();
        }

        void EnsureUpscalerInit()
        {
            if (upscalerInitTried) return;
            upscalerInitTried = true;
            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr,exePath,MAX_PATH);
            auto dir = Path(exePath).parent_path();
            std::vector<std::wstring> search = { dir.wstring(), (dir / L"plugins").wstring() };
            camera.GetUpscaler().Init(device.device.Get(),search,dir.wstring(),Log);
        }

        bool Draw(const RS::Archive::Record& r, const Settings& settings, bool resetHistory)
        {
            if (!camera.Ready()) return false;
            const bool wantUpscale = settings.upscale != RS::DX12::UpscalerBackend::None;
            RS::DX12::RenderDimensions renderDim{ r.width, r.height };
            bool useUpscale = false;
            if (wantUpscale)
            {
                EnsureUpscalerInit();
                auto& up = camera.GetUpscaler();
                if (up.HasFsr() || up.HasDlss())
                {
                    renderDim = RS::DX12::ComputeRenderSize(r.width,r.height,settings.quality);
                    if (configuredBackend != settings.upscale ||
                        configuredRenderW != renderDim.width || configuredRenderH != renderDim.height ||
                        configuredDisplayW != r.width || configuredDisplayH != r.height)
                    {
                        auto* initCmd = device.BeginImmediate();
                        if (up.CreateUpscaler(initCmd,settings.upscale,renderDim.width,renderDim.height,r.width,r.height,true,0,Log))
                        {
                            configuredBackend = settings.upscale;
                            configuredRenderW = renderDim.width;
                            configuredRenderH = renderDim.height;
                            configuredDisplayW = r.width;
                            configuredDisplayH = r.height;
                        }
                        else configuredBackend = RS::DX12::UpscalerBackend::None;
                        RequireGpu(device.SubmitImmediate(),"offline upscaler create");
                    }
                    useUpscale = up.ActiveBackend() != RS::DX12::UpscalerBackend::None;
                }
            }
            if (!useUpscale)
            {
                renderDim = { r.width, r.height };
                displayTarget.Reset();
            }
            else if (!displayTarget || displayTarget->GetDesc().Width != r.width || displayTarget->GetDesc().Height != r.height)
                displayTarget = Target(device,r.width,r.height);
            if (!target || target->GetDesc().Width != renderDim.width || target->GetDesc().Height != renderDim.height)
                target = Target(device,renderDim.width,renderDim.height);
            const auto deadline = GetTickCount64()+180000;
            do
            {
                auto* cmd = device.BeginImmediate();
                const auto result = camera.Render(cmd,0,{renderDim.width,renderDim.height,target.Get()},Log);
                bool upscaled = false;
                if (!result.failed && !result.pending && useUpscale && result.color && result.depth && result.motion)
                {
                    D3D12_RESOURCE_BARRIER toRead[3]{};
                    ID3D12Resource* inputs[3] = { result.color, result.depth, result.motion };
                    for (int k=0; k<3; ++k)
                    {
                        toRead[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        toRead[k].Transition.pResource = inputs[k];
                        toRead[k].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        toRead[k].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    }
                    cmd->ResourceBarrier(3,toRead);
                    upscaled = camera.UpscaleResult(cmd,result,displayTarget.Get(),
                        renderDim.width,renderDim.height,r.width,r.height,
                        16.6667f,settings.sharpness,RS::Archive::VerticalFov(camera.Frame()->WorldToClip),resetHistory,Log);
                    for (int k=0; k<3; ++k)
                        std::swap(toRead[k].Transition.StateBefore,toRead[k].Transition.StateAfter);
                    cmd->ResourceBarrier(3,toRead);
                }
                RequireGpu(device.SubmitImmediate(),"offline scene camera");
                Require(!result.failed,"offline camera failed");
                if (!result.pending)
                {
                    if (useUpscale && !upscaled) displayTarget.Reset();
                    return result.color==target.Get();
                }
                Sleep(10);
            } while (GetTickCount64()<deadline);
            throw std::runtime_error("scene pipelines did not finish in time");
        }
    };

    void FreezeView(RS::FrameData& frame)
    {
        // Hold the view still while advancing the random sequence and history.
        for (int i=0; i<4; ++i)
        {
            const auto& row = frame.WorldToClip[i];
            auto& prev = frame.RelativeWorldToPreviousClip[i];
            std::memcpy(prev,row,sizeof(prev));
            for (int j=0; j<3; ++j) prev[3] += row[j]*frame.EyePosition[j];
        }
        std::memcpy(frame.PreviousJitter,frame.Jitter,sizeof(frame.Jitter));
        frame.Flags &= ~RS::ReflectionFlags::ResetCache;
        frame.Flags |= RS::ReflectionFlags::HistoryValid;
    }

    void SaveGuides(Player& player, const Path& root, unsigned source, const RS::Archive::Record& record)
    {
        const auto dir = root/std::to_string(source);
        Require(std::filesystem::create_directory(dir),"cannot create guide frame");
        auto manifest = Open(dir/"guides.csv",L"wbx");
        auto* csv = manifest.get();
        const auto& f = *player.camera.Frame();
        std::fprintf(csv,"source,frame,width,height,gi_mode,jitter_x,jitter_y,near,far,fov_y,channel,format,bytes\n");
        ComPtr<ID3D12Resource> buffer;
        bool available = player.camera.VisitReconstruction([&](const char* name, ID3D12Resource* image,
            D3D12_RESOURCE_STATES state, UINT giMode) {
            Require(image!=nullptr,"missing guide");
            const auto d = image->GetDesc();
            Require(d.Width>=record.width && d.Height>=record.height,"guide rectangle exceeds texture");
            unsigned stride = 0;
            switch (d.Format)
            {
            case DXGI_FORMAT_R16G16B16A16_FLOAT: stride=8; break;
            case DXGI_FORMAT_R16G16_FLOAT:
            case DXGI_FORMAT_R32_FLOAT: stride=4; break;
            case DXGI_FORMAT_R16_FLOAT: stride=2; break;
            case DXGI_FORMAT_R8_UNORM: stride=1; break;
            default: throw std::runtime_error("unsupported guide format");
            }
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
            ReadTarget(player.device,image,buffer,layout,state);
            auto file=Open(dir/(std::string(name)+".bin"),L"wbx");
            void* mapped=nullptr;
            Require(SUCCEEDED(buffer->Map(0,nullptr,&mapped)),"guide readback failed");
            const size_t bytes = size_t(stride)*record.width;
            const auto* data = static_cast<const uint8_t*>(mapped)+layout.Offset;
            bool ok = true;
            for (unsigned y=0;y<record.height && ok;++y)
                ok = std::fwrite(data+size_t(y)*layout.Footprint.RowPitch,1,bytes,file.get())==bytes;
            D3D12_RANGE none{};
            buffer->Unmap(0,&none);
            Require(ok && std::fclose(file.release())==0,"cannot write guide");
            std::fprintf(csv,"%u,%u,%u,%u,%u,%.9g,%.9g,%.9g,%.9g,%.9g,%s,%u,%zu\n",
                source,f.FrameIndex,record.width,record.height,giMode,f.Jitter[0],f.Jitter[1],f.NearClip,f.FarClip,
                RS::Archive::VerticalFov(f.WorldToClip),name,unsigned(d.Format),bytes*record.height);
        });
        Require(available,"guide export requires an active NRD camera");
        Require(!std::ferror(csv) && std::fclose(manifest.release())==0,"cannot write guide manifest");
    }

    void GeometryStudy(Player& player, RS::Packet& packet, const RS::Archive::Record& record,
        const Settings& settings, const Path& output, bool sweep, unsigned parameter)
    {
        auto& frame=packet.Frame;
        FreezeView(frame);
        auto file=Open(output,L"wbx");
        auto* csv=file.get();
        if (sweep)
            std::fprintf(csv,"step,scale,frame,build_cpu_ms,camera_gpu_ms,visibility_ms,direct_ms,placed,active_pages,"
                "source_triangles,shown_triangles,half,quarter,tenth,occluded,outside,shared,cached,builds,waiting,"
                "deferred,rejected,page_bytes,budget_bytes,tlas_rebuild,tlas_update,tlas_skip\n");
        // Start with the unmodified source, then traverse both directions
        // to expose asymmetric cache misses. Keep frame jitter and pose fixed.
        constexpr int sequence[]={-1,1,2,4,8,16,32,16,8,4,2,1};
        const unsigned samples=sweep?parameter:1u;
        packet.GeometryBytes=packet.TextureBytes=0;
        packet.MotionOnly=1;
        for (unsigned step=0;step<(sweep?std::size(sequence):1u);++step)
        {
            player.camera.SetDetailScale(sweep?float(sequence[step]):float(parameter));
            auto prior=player.camera.GeometryTimings();
            // Each query readback is for the preceding submission. Keep its
            // scene stats and TLAS decisions paired even on the drain draw.
            constexpr unsigned warmup=24;
            for (unsigned i=0;i<=warmup+samples;++i)
            {
                auto serial=player.camera.LastRasterTimings().sequence;
                ++frame.FrameIndex;
                ++packet.FrameSerial;
                ++packet.Serial;
                Require(player.camera.Update(packet,player.device.device.Get(),player.device.queue.Get(),Log),
                    "geometry study scene update failed");
                Require(player.Draw(record,settings,false),"geometry study draw failed");
                auto current=player.camera.GeometryTimings();
                if (sweep && i>warmup)
                {
                    const auto& timing=player.camera.LastRasterTimings();
                    Require(timing.sequence!=serial && timing.frame+1u==frame.FrameIndex && timing.mode==frame.Fx.Debug,
                        "missing or stale geometry study timings");
                    double gpu=0;
                    for (auto ms:timing.ms) gpu+=ms;
                    std::fprintf(csv,"%u,%.3f,%u,%.6f,%.6f,%.6f,%.6f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%u,%u,%u\n",
                        step,prior.scale,timing.frame,prior.buildMs,gpu,timing.ms[1],timing.ms[8],prior.placed,
                        prior.active,prior.source,prior.shown,prior.halfCount,prior.quarterCount,prior.tenthCount,
                        prior.occluded,prior.outside,prior.shared,prior.cached,prior.builds,prior.waiting,prior.deferred,
                        prior.rejected,prior.bytes,prior.budget,prior.tlas&1u,(prior.tlas>>1u)&1u,(prior.tlas>>2u)&1u);
                }
                prior=current;
            }
            if (!sweep) player.camera.InspectGeometry(csv);
            Require(!std::ferror(csv) && std::fflush(csv)==0,"geometry CSV write failed");
        }
    }

    void AdvanceFrozen(Player& player, RS::Packet& packet, const RS::Archive::Record& record,
        const Settings& settings, bool resubmit)
    {
        auto& frame = packet.Frame;
        ++frame.FrameIndex;
        ++packet.FrameSerial;
        // Keep the original placements and resident poses. Advance the
        // producer serial to exercise detail admission and static reuse
        // without re-sending the last archive record's resource deltas.
        if (resubmit)
        {
            packet.GeometryBytes=packet.TextureBytes=0;
            packet.MotionOnly=1;
            ++packet.Serial;
        }
        Require(player.camera.Update(packet,player.device.device.Get(),player.device.queue.Get(),Log),
            "frozen scene update failed");
        Require(player.Draw(record,settings,false),"frozen draw failed");
    }

    // Readback stalls the CPU. Measure output stability in its own run
    // and join each observation with the timing metadata one draw later.
    void StabilityStudy(Player& player, RS::Packet& packet, const RS::Archive::Record& record,
        const Settings& settings, uint32_t mode, uint32_t source, const Path& output, bool resubmit)
    {
        constexpr unsigned Warmup=128, Samples=128;
        FreezeView(packet.Frame);
        auto file=Open(output,L"wbx");
        auto* csv=file.get();
        std::fprintf(csv,"source,mode,width,height,sampling,sampling_domains,path_depth,rr_second,rr_third,study,camera_budget_ms,camera_level,frame,pixels,mean_luma,log_variance,spikes");
        for (auto lag : RS::CameraStability::Lags) std::fprintf(csv,",log_rms_%u",lag);
        std::fputc('\n',csv);
        ComPtr<ID3D12Resource> buffer;
        RS::CameraStability study;
        RS::CameraStability::Result previous{};
        for (unsigned i=0;i<=Warmup+Samples;++i)
        {
            const auto sequence=player.camera.LastRasterTimings().sequence;
            AdvanceFrozen(player,packet,record,settings,resubmit);
            if (i<Warmup) continue;
            if (i>Warmup)
            {
                const auto& t=player.camera.LastRasterTimings();
                Require(t.sequence!=sequence && t.frame+1u==packet.Frame.FrameIndex && t.mode==mode,
                    "stale camera state for temporal measurement");
                std::fprintf(csv,"%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.9g",source,mode,record.width,record.height,
                    t.sampling,t.domains,t.pathPolicy.depth,t.pathPolicy.second,t.pathPolicy.third,t.pathPolicy.study,
                    t.cameraBudgetMs,t.cameraLevel,t.frame,previous.samples,previous.mean);
                std::fprintf(csv,",%.12g,%u",previous.logVariance,previous.spikes);
                for (size_t j=0;j<previous.rms.size();++j)
                {
                    std::fputc(',',csv);
                    if (i-Warmup>RS::CameraStability::Lags[j]) std::fprintf(csv,"%.9g",previous.rms[j]);
                }
                std::fputc('\n',csv);
            }
            if (i==Warmup+Samples) break;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
            ReadTarget(player.device,player.OutputTarget(),buffer,layout);
            void* mapped=nullptr;
            Require(SUCCEEDED(buffer->Map(0,nullptr,&mapped)),"temporal readback map failed");
            previous=study.Observe(record.width,record.height,[&](unsigned x,unsigned y) {
                const auto* row=static_cast<const uint8_t*>(mapped)+layout.Offset+size_t(y)*layout.Footprint.RowPitch;
                const auto* rgb=reinterpret_cast<const uint16_t*>(row)+4u*x;
                return 0.2126f*LinearHalf(rgb[0])+0.7152f*LinearHalf(rgb[1])+0.0722f*LinearHalf(rgb[2]);
            });
            const D3D12_RANGE none{};
            buffer->Unmap(0,&none);
        }
        Require(!std::ferror(csv) && std::fclose(file.release())==0,"cannot write temporal CSV");
    }

    struct TimedFrame
    {
        RS::DX12::RasterTimings timing;
        unsigned source, width, height;
    };

    void WriteTimings(Player& player, const Path& output, const std::vector<TimedFrame>& samples, bool summarize)
    {
        using Timing = RS::DX12::RasterTimings;
        auto file = Open(output,L"wbx");
        player.device.ReportVideoMemory();
        auto* csv = file.get();
        std::fprintf(csv,"stat,source,mode,width,height,disable,perf,gi_mode,sampling,frame,total_ms");
        for (auto name : Timing::Names) std::fprintf(csv,",%s_ms",name);
        std::fprintf(csv,",census");
        for (auto name : Timing::EventNames) std::fprintf(csv,",%s",name);
        std::fprintf(csv,",split_mask,sun_dormant,sun_changed_keys,sun_rebuilt,sun_deferred_mask,sun_late,sun_rotated,film_slots,hit_batches,film_queue,capacity_width,capacity_height");
        for (auto name : Timing::InvocationNames) std::fprintf(csv,",%s",name);
        for (auto name : Timing::DetailNames) std::fprintf(csv,",%s",name);
        for (auto name : Timing::SamplingNames) std::fprintf(csv,",%s",name);
        std::fprintf(csv,",camera_budget_ms,camera_level,world_cache_bytes,sampling_domains,path_depth,rr_second,rr_third,study");
        using Work = decltype(Timing::shadows);
        for (auto group : Work::Groups)
            for (auto field : Work::Fields)
                std::fprintf(csv,",%s_%s",group,field);
        std::fputc('\n',csv);
        std::array<std::vector<double>,1+Timing::Count> columns{};
        for (auto& values : columns) values.resize(samples.size());
        auto prefix = [&](const char* stat, const TimedFrame& row) {
            const auto& t = row.timing;
            std::fprintf(csv,"%s,%u,%u,%u,%u,%u,%u,%u,%u,",stat,row.source,t.mode,row.width,row.height,t.options,t.perf,t.giMode,t.sampling);
        };
        for (size_t i=0; i<samples.size(); ++i)
        {
            const auto& t = samples[i].timing;
            prefix("sample",samples[i]);
            std::fprintf(csv,"%u",t.frame);
            for (size_t j=0; j<t.ms.size(); ++j)
            {
                columns[j+1][i] = t.ms[j];
                columns[0][i] += t.ms[j];
            }
            for (const auto& values : columns) std::fprintf(csv,",%.6f",values[i]);
            std::fprintf(csv,",%u",unsigned(t.census));
            for (size_t j=0;j<t.events.size();++j)
            {
                std::fputc(',',csv);
                if (t.census || (t.independent && j<4)) std::fprintf(csv,"%u",t.events[j]);
            }
            std::fprintf(csv,",%u,%u,%u,%u,%u",t.splitMask,t.dormant,t.changedKeys,t.rebuilt,t.deferred);
            std::fprintf(csv,",%u,%u,%u",t.lateSun,t.rotatedSun,t.filmSlots);
            std::fprintf(csv,",%u,%u,%u,%u",t.batches,t.filmQueue,t.capacityWidth,t.capacityHeight);
            for (size_t j=0;j<Timing::InvocationCount;++j)
            {
                std::fputc(',',csv);
                if (t.measuredMask&(1u<<j)) std::fprintf(csv,"%llu",static_cast<unsigned long long>(t.invocations[j]));
            }
            for (size_t j=0;j<Timing::DetailCount;++j)
            {
                std::fputc(',',csv);
                if (t.census && (t.batches==1 || j<Timing::DetailCount-Timing::InvocationCount))
                    std::fprintf(csv,"%.6f",t.detailMs[j]);
            }
            for (auto value : t.samplingEvents)
            {
                std::fputc(',',csv);
                if (t.census) std::fprintf(csv,"%u",value);
            }
            std::fprintf(csv,",%u,%u,%u,%u,%u,%u,%u,%u",t.cameraBudgetMs,t.cameraLevel,t.worldCacheBytes,t.domains,
                t.pathPolicy.depth,t.pathPolicy.second,t.pathPolicy.third,t.pathPolicy.study);
            for (const auto& group : t.shadows.values)
                for (auto value : group)
                {
                    std::fputc(',',csv);
                    if (t.shadows.valid) std::fprintf(csv,"%llu",static_cast<unsigned long long>(value));
                }
            std::fputc('\n',csv);
        }
        if (!summarize)
        {
            Require(!std::ferror(csv) && std::fclose(file.release())==0,"cannot write trajectory CSV");
            return;
        }
        constexpr unsigned Samples=60;
        Require(samples.size()==Samples,"missing benchmark observations");
        for (auto& values : columns) std::sort(values.begin(),values.end());
        auto summary = [&](const char* stat, auto reduce) {
            prefix(stat,samples.front());
            for (const auto& values : columns) std::fprintf(csv,",%.6f",reduce(values));
            for (size_t j=0;j<=Timing::EventCount+Timing::DetailCount+Timing::SamplingCount+Timing::InvocationCount+Work::ColumnCount+20;++j) std::fputc(',',csv);
            std::fputc('\n',csv);
        };
        summary("mean",[](const auto& values) {
            double sum = 0;
            for (double v : values) sum += v;
            return sum/values.size();
        });
        summary("p50",[](const auto& v) { return (v[Samples/2-1]+v[Samples/2])*0.5; });
        summary("p95",[](const auto& v) { return v[(95*Samples+99)/100-1]; });
        Require(!std::ferror(csv) && std::fclose(file.release())==0,"cannot write benchmark CSV");
    }

    void Benchmark(Player& player, RS::Packet& packet, const RS::Archive::Record& record,
                   const Settings& settings, uint32_t mode, uint32_t source, const Path& output, bool resubmit, bool startup)
    {
        // Cover both 60-frame demand samples and the readback lag before
        // measuring. Use identical frame indices with scheduling disabled.
        const unsigned warmup = startup ? 0u : 129u;
        std::vector<TimedFrame> samples;
        samples.reserve(60);
        auto& frame = packet.Frame;
        FreezeView(frame);
        // Renderer<1> reads the preceding frame at the next slot reuse.
        // Cold runs retain the initial draw. Steady runs exclude it and 128 warmup frames.
        for (unsigned i=0; i<warmup+60u; ++i)
        {
            const auto sequence = player.camera.LastRasterTimings().sequence;
            AdvanceFrozen(player,packet,record,settings,resubmit);
            if (i < warmup) continue;
            const auto& timing = player.camera.LastRasterTimings();
            Require(timing.sequence != sequence && timing.frame+1u == frame.FrameIndex && timing.mode == mode,
                "missing or stale GPU timestamps for benchmark frame");
            samples.push_back({timing,source,record.width,record.height});
        }

        WriteTimings(player,output,samples,true);
    }

    int Run(int argc, wchar_t** argv, RS::Archive::LegacyUpgrade upgrade, uint32_t legacyDisplay)
    {
        const bool blas = argc>=2 && std::wstring_view(argv[1])==L"--scene-blas-study";
        const bool sweep = argc>=2 && std::wstring_view(argv[1])==L"--scene-lod-sweep";
        const bool study = sweep || (argc>=2 && std::wstring_view(argv[1])==L"--scene-geometry");
        const bool converged = argc>=2 && std::wstring_view(argv[1])==L"--scene-converged";
        const bool replay = converged || (argc>=2 && std::wstring_view(argv[1])==L"--scene-replay");
        const bool stability = argc>=2 && std::wstring_view(argv[1])==L"--scene-stability";
        const bool trajectory = argc>=2 && std::wstring_view(argv[1])==L"--scene-trajectory";
        const bool startup = argc>=2 && std::wstring_view(argv[1])==L"--scene-startup";
        const bool benchmark = trajectory || startup || stability || (argc>=2 && std::wstring_view(argv[1])==L"--scene-benchmark");
        const bool reference = argc>=2 && std::wstring_view(argv[1])==L"--scene-reference";
        Require(argc>=4 && argc<=((replay || trajectory) ? 12 : benchmark ? 11 : reference ? 7 : 9),"expected input, output, optional mode, frame, history, overrides, settings");
        const Path output(argv[3]);
        if (std::wstring_view(argv[1])==L"--scene-demo")
        {
            const std::wstring_view name(argv[2]);
            Require(argc==4 && (name==L"materials" || name==L"effects" || name==L"lighting" || name==L"transmission"),
                "expected materials, effects, lighting or transmission and output");
            auto file = Open(output,L"wbx");
            auto scene = std::make_unique<RS::Packet>();
            if (name==L"effects") EffectStudy::Write(file.get(),*scene);
            else if (name==L"transmission") TransmissionStudy::Write(file.get(),*scene);
            else if (name==L"lighting") LightingStudy::Write(file.get(),*scene);
            else MaterialStudy::Write(file.get(),*scene);
            Require(std::fclose(file.release())==0,"cannot close scene archive");
            Log("Scene demo written: %u frames",scene->FrameSerial);
            return 0;
        }
        auto input = Open(argv[2],L"rb");
        auto packet = std::make_unique<RS::Packet>();
        if (std::wstring_view(argv[1])==L"--scene-import")
        {
            Require(argc==4,"expected staged model and output");
            auto file = Open(output,L"wbx");
            try
            {
                SceneImport::Convert(input.get(),file.get(),*packet);
                Require(std::fclose(file.release())==0,"cannot close imported archive");
            }
            catch (...)
            {
                file.reset();
                DeleteFileW(output.c_str());
                throw;
            }
            Log("Imported scene written: %u instances",packet->InstanceCount);
            return 0;
        }
        RS::Archive::Reader reader(input.get(),upgrade);
        if (std::wstring_view(argv[1])==L"--scene-info")
        {
            Inspect(reader,*packet,output);
            return 0;
        }
        Require(!blas || (argc<=7 && (argc<7 || Number(argv[6])<=1)), "BLAS study expects optional mode, frame and size query flag");
        Require(!study || argc<=7,"geometry expects input, CSV, optional mode, frame and samples or scale");
        const unsigned parameter=study && argc>6?Number(argv[6]):(sweep?30u:1u);
        Require(!study || (parameter>0 && parameter<=(sweep?600u:32u)),"invalid geometry study setting");
        const uint32_t samples = reference && argc>4 ? Number(argv[4]) : 64u;
        Require(samples>0,"reference needs at least one sample");
        const uint32_t mode = reference ? 22u : argc>4 ? Number(argv[4]) : 21u;
        Require(RS::CameraView(mode),"choose view 15 or 17 through 22");
        uint32_t last = argc>5 ? Number(argv[5]) : 0;
        if (!last) last = reader.Count();
        Require(last<=reader.Count(),"scene frame out of range");
        Require(!(benchmark || study || blas) || mode==21u || mode==22u,"measurement requires mode 21 or 22");
        // The optional trajectory readbacks serialize the queue. Keep them out
        // of timing comparisons and retain the whole history before the window.
        const bool exportMotion = trajectory && argc==12;
        const uint32_t motionFrames = exportMotion ? Number(argv[11]) : 0u;
        Require(!exportMotion || (motionFrames>=2 && motionFrames<=32 && motionFrames<=last),
            "motion export needs 2 to 32 available frames");
        const bool overrideBudget = (benchmark && argc>=11) || (replay && argc==12);
        const uint32_t cameraBudget = overrideBudget ? Number(argv[benchmark ? 10 : 11]) : 0u;
        Require(cameraBudget<=100u,"camera GPU budget must be 0 to 100 ms");
        const bool overrideSampling = (benchmark || replay) && argc>9;
        uint32_t sampling = 0, domains = DxrReflections::DefaultDomains;
        RS::CameraPathPolicy policy{};
        Require(!overrideSampling || RS::Archive::ParseSampling(argv[9],DxrReflections::AllowedDomains,sampling,domains,policy),
            "invalid sampling mask, domains or path policy");
        Require(!policy.Pack() || mode==22u,"depth and roulette require PT");
        const uint32_t history = !blas && !study && !benchmark && !reference && argc>6 ? Number(argv[6]) : 0;
        const bool overrideMask=benchmark && argc>6;
        uint32_t mask=0;
        Require(!overrideMask || RS::Archive::ParseMask(argv[6],RS::RasterDisable::UserMask,mask),
            "invalid raster disable mask");
        const uint32_t census=benchmark && argc>7 ? Number(argv[7]) : 0;
        const uint32_t resubmit=benchmark && argc>8 ? Number(argv[8]) : 0;
        Require(census<=1 && resubmit<=1,"census and resubmit must be 0 or 1");
        const bool preview = std::wstring_view(argv[1])==L"--scene-preview";
        Require(!preview || (!history && argc==9),"preview requires a settings path and zero history");
        auto materials = !benchmark && argc>7 && std::wstring_view(argv[7])!=L"-" ? LoadOverrides(argv[7]) : RS::MaterialLibrary{};
        const auto settings = !benchmark && argc>8 && std::wstring_view(argv[8])!=L"-" ?
            LoadSettings(argv[8]) : Settings{};
        auto motionDir = output;
        if (exportMotion)
        {
            motionDir.replace_extension(".frames");
            Require(!census && std::filesystem::create_directory(motionDir),
                "motion export needs an unprofiled run and a new output directory");
        }
        RS::ViewSequence sequence;
        auto player = std::make_unique<Player>();
        SelectDevice(player->device,player->camera);
        File blasFile(nullptr,&std::fclose);
        if (blas)
        {
            blasFile=Open(output,L"wbx");
            player->camera.EnableOfflineSizeQueries(argc==7 && Number(argv[6])!=0);
            std::fprintf(blasFile.get(),"frame,built,refits,reused_poses,resident,dynamic,opaque,cutout,blas_bytes,resident_texture_bytes,tlas_rebuild,tlas_update,tlas_skip,queried,query_original_bytes,query_compact_bytes\n");
        }
        player->camera.SetSamplingDomains(domains);
        player->camera.SetPathPolicy(policy);
        const wchar_t* channel = replay && argc>=11 ? argv[10] : reference && argc==7 ? argv[6] : nullptr;
        const bool guides = !converged && replay && channel && std::wstring_view(channel)==L"guides";
        if (guides)
        {
            Require((mode==21u || mode==22u) && settings.upscale==RS::DX12::UpscalerBackend::None,
                "guide export needs native Hybrid or PT");
            Require(std::filesystem::create_directory(output),"guide export needs a new directory");
            player->camera.SetExportGuides(true);
        }
        else if (channel && std::wstring_view(channel)!=L"beauty")
        {
            Require(mode==22u && settings.upscale==RS::DX12::UpscalerBackend::None,
                "diagnostic output needs native PT");
            player->diagnostic = DiagnosticChannel(channel);
            player->camera.SetCameraDiagnostic(player->diagnostic);
        }
        // Retain original camera data for single-frame comparisons. Reapplying
        // controls to already adjusted values would accumulate rotations and gain.
        auto original = std::make_unique<RS::FrameData>();
        auto preceding = std::make_unique<RS::FrameData>();
        RS::Archive::Record selected{}, previousRecord{};
        std::vector<TimedFrame> pathTimings;
        unsigned previousFrame = 0;
        auto collectPrevious = [&](unsigned source, uint64_t before) {
            const auto& t = player->camera.LastRasterTimings();
            Require(t.sequence!=before && t.frame==previousFrame && t.mode==mode,
                "missing or stale trajectory timestamps");
            pathTimings.push_back({t,source,previousRecord.width,previousRecord.height});
        };
        bool drawn = false;
        for (uint32_t i=1; i<=last; ++i)
        {
            const auto r = reader.Next(*packet);
            auto& f = packet->Frame;
            if (f.Tickers.Count && !(f.Tickers.LensReplayMask & 128u))
                f.Tickers.LensReplayMask |= legacyDisplay;
            if (preview && i+1==last) *preceding = f;
            if ((benchmark || reference || study || converged) && i==last) selected = r;
            if (study)
            {
                f.SceneEpoch|=RS::DetailEpoch;
                packet->RasterDisabled|=RS::RasterDisable::ScreenInputs;
                packet->RasterDisabled&=~RS::RasterDisable::PinDetail;
                f.Flags&=~RS::ReflectionFlags::Profile;
            }
            if (overrideSampling)
            {
                Require(RS::IndependentCamera(mode,packet->RasterDisabled),"sampling needs an independent camera");
                f.Sampling = sampling;
                if (overrideBudget) f.CameraBudgetMs = cameraBudget;
            }
            if (overrideMask || converged)
            {
                packet->RasterDisabled=(packet->RasterDisabled & ~RS::RasterDisable::UserMask) | mask;
                if (census) f.Flags |= RS::ReflectionFlags::Profile;
                else f.Flags &= ~RS::ReflectionFlags::Profile;
            }
            if (policy.study & RS::CameraStudy::Unified)
                packet->RasterDisabled &= ~RS::RasterExperiment::CompactedBounce;
            if (policy.study & RS::CameraStudy::General)
                packet->RasterDisabled &= ~RS::RasterExperiment::FastDiffuse;
            if (policy.study & RS::CameraStudy::NoShadowMaps)
                packet->RasterDisabled |= RS::RasterDisable::HybridMaps;
            if (preview && i==last)
            {
                *original = f;
                selected = r;
            }
            if (r.changed) materials.Apply(*packet);
            Require(sequence.Apply(f,settings.view),"invalid camera basis or light settings");
            if (settings.upscale != RS::DX12::UpscalerBackend::None)
            {
                const auto dim = RS::DX12::ComputeRenderSize(r.width,r.height,settings.quality);
                const auto j = RS::DX12::HaltonJitter(f.FrameIndex,dim.width,r.width);
                f.PreviousJitter[0] = f.Jitter[0];
                f.PreviousJitter[1] = f.Jitter[1];
                f.Jitter[0] = j.x;
                f.Jitter[1] = j.y;
            }
            Require(RS::SelectCamera(f,mode,drawn && (f.Flags & RS::ReflectionFlags::HistoryValid)),
                "unsupported offline camera");
            if (reference)
            {
                packet->RasterDisabled = RS::RasterDisable::ScreenInputs | RS::RasterDisable::Spatial |
                    RS::RasterDisable::Adaptive | RS::RasterDisable::StaticHistory | RS::RasterDisable::BounceCache |
                    RS::RasterDisable::Reservoirs | RS::RasterDisable::BounceQueue | RS::RasterExperiment::NoNrd |
                    (packet->RasterDisabled & RS::RasterExperiment::NoClouds);
                f.Sampling = RS::CameraSampling::Reference;
                f.Flags &= ~(RS::ReflectionFlags::HistoryValid | RS::ReflectionFlags::Adaptive | RS::ReflectionFlags::Reservoirs);
                f.CameraBudgetMs = 0;
                f.TargetMs = 0.f;
            }
            Require(player->camera.Update(*packet,player->device.device.Get(),player->device.queue.Get(),Log),
                "failed to restore scene");
            if (blas)
            {
                player->camera.WriteBlasStats(blasFile.get());
                continue;
            }
            // Always consume preceding uploads, even for single-frame exports.
            if (trajectory || i+history>=last)
            {
                const auto before = player->camera.LastRasterTimings().sequence;
                drawn = player->Draw(r,settings,!drawn);
                if (trajectory)
                {
                    Require(drawn,"no camera for trajectory frame");
                    if (i>1u) collectPrevious(i-1u,before);
                    previousRecord=r;
                    previousFrame=f.FrameIndex;
                    if (i>last-motionFrames)
                        Save(player->device,player->OutputTarget(),motionDir/(std::to_string(i)+".pfm"),mode,settings.exposure);
                }
                if (guides)
                {
                    Require(drawn,"no camera for guide frame");
                    SaveGuides(*player,output,i,r);
                }
            }
        }
        if (blas)
        {
            Require(!std::ferror(blasFile.get()) && std::fclose(blasFile.release())==0,"cannot write BLAS study");
            return 0;
        }
        Require(drawn,"no drawable geometry at selected frame");
        if (guides) return 0;
        if (converged)
        {
            Require((mode==21u || mode==22u) && !history && settings.upscale==RS::DX12::UpscalerBackend::None,
                "converged export requires a native camera and zero preceding frames");
            FreezeView(packet->Frame);
            for (unsigned i=0;i<129u;++i) AdvanceFrozen(*player,*packet,selected,settings,true);
            const auto& t=player->camera.LastRasterTimings();
            Require(t.frame+1u==packet->Frame.FrameIndex && t.mode==mode && t.pathPolicy==policy,
                "missing or stale converged camera state");
        }
        if (study)
        {
            GeometryStudy(*player,*packet,selected,settings,output,sweep,parameter);
            return 0;
        }
        if (benchmark)
        {
            if (stability) StabilityStudy(*player,*packet,selected,settings,mode,last,output,resubmit!=0);
            else if (trajectory)
            {
                const auto before=player->camera.LastRasterTimings().sequence;
                AdvanceFrozen(*player,*packet,selected,settings,false);
                collectPrevious(last,before);
                WriteTimings(*player,output,pathTimings,false);
            }
            else Benchmark(*player,*packet,selected,settings,mode,last,output,resubmit!=0,startup);
            return 0;
        }
        if (reference)
        {
            auto sum = std::make_unique<ReferenceImage>();
            auto& f = packet->Frame;
            for (uint32_t i=0;i<samples;++i)
            {
                if (i)
                {
                    ++f.FrameIndex;
                    ++packet->FrameSerial;
                    f.Flags &= ~(RS::ReflectionFlags::ResetCache | RS::ReflectionFlags::HistoryValid);
                    Require(player->camera.Update(*packet,player->device.device.Get(),player->device.queue.Get(),Log),
                        "reference scene update failed");
                    Require(player->Draw(selected,settings,true),"reference draw failed");
                }
                Save(player->device,player->OutputTarget(),output,mode,settings.exposure,sum.get(),samples);
            }
            Log("Scene reference complete: frame %u, %u samples",last,samples);
            return 0;
        }
        if (!preview)
        {
            Save(player->device,player->OutputTarget(),output,mode,settings.exposure);
            Log("Scene replay complete: frame %u of %u, view %u",last,reader.Count(),mode);
            return 0;
        }

        // A private pipe carries a single view ID per request. Publish each
        // completed bitmap with a rename so a viewer cannot read partial rows.
        input.reset();
        uint32_t version = 0;
        auto publish = [&](UINT view, float exposure)
        {
            Path name = output;
            if (version) name += L"."+std::to_wstring(version)+L".bmp";
            Path temp = name;
            temp += L".part";
            Save(player->device,player->OutputTarget(),temp,view,exposure);
            Require(MoveFileW(temp.c_str(),name.c_str())!=0,"cannot publish preview");
            Log("Scene preview %u ready: frame %u, view %u",version,last,view);
            ++version;
        };
        publish(mode,settings.exposure);
        HANDLE commands = GetStdHandle(STD_INPUT_HANDLE);
        if (!commands || commands==INVALID_HANDLE_VALUE || GetFileType(commands)!=FILE_TYPE_PIPE) return 0;
        BYTE next = 0;
        DWORD read = 0;
        while (ReadFile(commands,&next,1,&read,nullptr) && read==1)
        {
            auto change = LoadSettings(argv[8]);
            RS::ViewSequence cameras;
            auto& current = packet->Frame;
            if (last>1)
            {
                current = *preceding;
                Require(cameras.Apply(current,change.view),"invalid previous camera");
            }
            current = *original;
            Require(cameras.Apply(current,change.view) && RS::SelectCamera(current,next,false),
                "invalid preview settings");
            player->camera.InvalidateHistory();
            Require(player->Draw(selected,change,true),"no geometry in preview");
            publish(next,change.exposure);
        }
        return 0;
    }

    int Command(int argc, wchar_t** argv, RS::Archive::LegacyUpgrade upgrade = nullptr, uint32_t legacyDisplay = 0)
    {
        int result = 1;
        try
        {
            if (argc>=4)
            {
                auto path = Path(argv[3]);
                path += L".log";
                gLog = _wfopen(path.c_str(),L"wbx");
            }
            result = Run(argc,argv,upgrade,legacyDisplay);
        }
        catch (const std::exception& e)
        {
            Log("Scene command failed: %s",e.what());
        }
        std::lock_guard lock(logMutex);
        if (gLog) std::fclose(gLog);
        gLog = nullptr;
        return result;
    }
}
