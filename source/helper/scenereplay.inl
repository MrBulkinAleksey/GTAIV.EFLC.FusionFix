// Standalone client of the scene and camera APIs. Included in main.cpp after Device.
namespace SceneReplay
{
    namespace RS = RenderScene;
    using RS::Archive::Require;
    using File = std::unique_ptr<std::FILE,decltype(&std::fclose)>;
    using Path = std::filesystem::path;
    using Camera = DxrReflections::Pass<1>;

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
        std::fprintf(file.get(),"protocol %u frames %u\n",RS::Version,reader.Count());
        for (uint32_t i=0; i<reader.Count(); ++i)
        {
            auto r = reader.Next(packet);
            std::fprintf(file.get(),"frame %u %ux%u source %u instances %u moving %u lights %u geometry %u textures %u\n",
                i+1,r.width,r.height,packet.Frame.FrameIndex,packet.InstanceCount,packet.DynamicCount,
                packet.Frame.LightCount,r.geometry,r.textures);
            const auto& f = packet.Frame;
            std::fprintf(file.get(),"eye %.4f %.4f %.4f sun %.4f %.4f %.4f intensity %.4f ambient %.4f fog %.6f\n",
                f.EyePosition[0],f.EyePosition[1],f.EyePosition[2],f.SunDirection[0],f.SunDirection[1],
                f.SunDirection[2],f.SunIntensity,f.AmbientScale,f.FogDensity);
            if (!r.changed) continue;
            for (size_t pos=0; pos<packet.TextureBytes;)
            {
                RS::TextureRecord t;
                std::memcpy(&t,packet.TextureData+pos,sizeof(t));
                pos += sizeof(t);
                auto size = size_t(t.Width)*t.Height*4;
                auto hash = RS::TextureKey(t,std::as_bytes(std::span(packet.TextureData+pos,size)));
                if (textures.insert(hash).second)
                    std::fprintf(file.get(),"texture %016llx %u %u slot %u %s\n",
                        static_cast<unsigned long long>(hash),t.Width,t.Height,t.Slot,(t.Flags & 1) ? "sRGB" : "linear");
                pos += size;
            }
            for (uint32_t j=0; j<packet.InstanceCount; ++j)
            {
                const auto& item = packet.Instances[j];
                if (meshes.insert(item.Id).second)
                    std::fprintf(file.get(),"mesh %016llx slot %u flags %08x\n",
                        static_cast<unsigned long long>(item.Id),item.DiffuseTextureSlot,item.Flags);
            }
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
            camera.SetAdapter(desc.VendorId,desc.DeviceId,false);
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

    void Save(Device& device, ID3D12Resource* target, const Path& output, UINT view, float exposure)
    {
        const auto d = target->GetDesc();
        UINT64 bytes = 0;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        device.device->GetCopyableFootprints(&d,0,1,0,&layout,nullptr,nullptr,&bytes);
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = bytes;
        b.Height = b.MipLevels = b.DepthOrArraySize = b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        ComPtr<ID3D12Resource> buffer;
        Require(SUCCEEDED(device.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&b,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&buffer))),"scene readback allocation failed");
        auto* cmd = device.BeginImmediate();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = target;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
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
        std::vector<uint8_t> lut(65536);
        for (UINT i=0; i<0x7c00u; ++i)
        {
            int e = int(i>>10);
            float v = std::ldexp(float((i&1023u)+(e ? 1024u : 0u)),e ? e-25 : -24);
            if (view==15 || view>=21) v = gain*v/(1.f+gain*v);
            lut[i] = uint8_t(std::lround(255.f*std::pow((std::min)(1.f,v),1.f/2.2f)));
        }
        std::vector<uint32_t> row(width);
        auto file = Open(output,L"wbx");
        void* mapped = nullptr;
        Require(SUCCEEDED(buffer->Map(0,nullptr,&mapped)),"scene readback map failed");
        bool ok = std::fwrite(&header,sizeof(header),1,file.get())==1 && std::fwrite(&info,sizeof(info),1,file.get())==1;
        for (UINT y=0; ok && y<d.Height; ++y)
        {
            auto* p = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mapped)+layout.Offset+size_t(y)*layout.Footprint.RowPitch);
            for (UINT x=0; x<width; ++x,p+=4)
                row[x] = 0xff000000u | (uint32_t(lut[p[0]])<<16) | (uint32_t(lut[p[1]])<<8) | lut[p[2]];
            ok = std::fwrite(row.data(),4,width,file.get())==width;
        }
        const D3D12_RANGE none{};
        buffer->Unmap(0,&none);
        Require(ok && std::fflush(file.get())==0,"scene image write failed");
    }

    uint32_t Number(const wchar_t* text)
    {
        wchar_t* end = nullptr;
        auto n = std::wcstoul(text,&end,10);
        Require(end!=text && !*end && n<=RS::Archive::MaxFrames,"invalid replay argument");
        return uint32_t(n);
    }

    struct Player
    {
        Device device;
        DxrScene::Scene scene;
        Camera camera;
        ComPtr<ID3D12Resource> target;

        ~Player()
        {
            device.Flush();
            camera.Release();
            if (device.fenceEvent) CloseHandle(device.fenceEvent);
        }

        bool Draw(const RS::Archive::Record& r)
        {
            if (!scene.HasTop()) return false;
            if (!target || target->GetDesc().Width != r.width || target->GetDesc().Height != r.height)
                target = Target(device,r.width,r.height);
            const auto deadline = GetTickCount64()+180000;
            do
            {
                auto* cmd = device.BeginImmediate();
                const auto result = camera.RenderCamera(cmd,device.queue.Get(),0,scene,target.Get(),Log);
                RequireGpu(device.SubmitImmediate(),"offline scene camera");
                if (result==Camera::CameraResult::Drawn) return true;
                if (result==Camera::CameraResult::Empty) return false;
                Require(result==Camera::CameraResult::Pending,"offline camera failed");
                Sleep(10);
            } while (GetTickCount64()<deadline);
            throw std::runtime_error("scene pipelines did not finish in time");
        }
    };

    int Run(int argc, wchar_t** argv)
    {
        Require(argc>=4 && argc<=9,"expected input, output, optional mode, frame, history, overrides, settings");
        const Path output(argv[3]);
        if (std::wstring_view(argv[1])==L"--scene-demo")
        {
            Require(argc==4 && std::wstring_view(argv[2])==L"materials","expected materials and output");
            auto file = Open(output,L"wbx");
            auto scene = std::make_unique<RS::Packet>();
            MaterialStudy::Write(file.get(),*scene);
            Require(std::fclose(file.release())==0,"cannot close scene archive");
            Log("Material study written: %u frames",MaterialStudy::Frames);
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
        RS::Archive::Reader reader(input.get());
        if (std::wstring_view(argv[1])==L"--scene-info")
        {
            Inspect(reader,*packet,output);
            return 0;
        }
        const uint32_t mode = argc>4 ? Number(argv[4]) : 21u;
        Require(mode==15 || (mode>=17 && mode<=22),"choose view 15 or 17 through 22");
        uint32_t last = argc>5 ? Number(argv[5]) : 0;
        if (!last) last = reader.Count();
        Require(last<=reader.Count(),"scene frame out of range");
        const uint32_t history = argc>6 ? Number(argv[6]) : 0;
        const bool preview = std::wstring_view(argv[1])==L"--scene-preview";
        Require(!preview || (!history && argc==9),"preview requires a settings path and zero history");
        auto materials = argc>7 && std::wstring_view(argv[7])!=L"-" ? LoadOverrides(argv[7]) : RS::MaterialLibrary{};
        const auto settings = argc>8 ? LoadSettings(argv[8]) : Settings{};
        RS::ViewSequence sequence;
        auto player = std::make_unique<Player>();
        SelectDevice(player->device,player->camera);
        // Retain original camera data for single-frame comparisons. Reapplying
        // controls to already adjusted values would accumulate rotations and gain.
        auto original = std::make_unique<RS::FrameData>();
        auto preceding = std::make_unique<RS::FrameData>();
        RS::Archive::Record selected{};
        bool drawn = false;
        for (uint32_t i=1; i<=last; ++i)
        {
            const auto r = reader.Next(*packet);
            auto& f = packet->Frame;
            if (preview && i+1==last) *preceding = f;
            if (preview && i==last)
            {
                *original = f;
                selected = r;
            }
            if (r.changed) materials.Apply(*packet);
            Require(sequence.Apply(f,settings.view),"invalid camera basis or light settings");
            Require(RS::SelectCamera(f,mode,drawn && (f.Flags & RS::ReflectionFlags::HistoryValid)),
                "unsupported offline camera");
            player->scene.Update(*packet,player->device.device.Get(),player->device.queue.Get(),Log,false);
            Require(!player->scene.Unavailable(),"failed to restore scene");
            // Always consume preceding uploads, even for single-frame exports.
            if (i+history>=last) drawn = player->Draw(r);
        }
        Require(drawn,"no drawable geometry at selected frame");
        if (!preview)
        {
            Save(player->device,player->target.Get(),output,mode,settings.exposure);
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
            Save(player->device,player->target.Get(),temp,view,exposure);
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
            Require(player->Draw(selected),"no geometry in preview");
            publish(next,change.exposure);
        }
        return 0;
    }

    int Command(int argc, wchar_t** argv)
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
            result = Run(argc,argv);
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
