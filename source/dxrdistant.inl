// CE render submissions. Copy before the caller reuses the upload buffers.
// Neither observer changes a game draw, its record count or its resources.
namespace DistantTraffic
{
    constexpr uint32_t BatchLimit = 1820;
    struct Record { float axis[3][4], position[4], tint[4]; };
    static_assert(sizeof(Record) == 80);
    struct Shape
    {
        Protocol::EffectCorner corners[64][3];
        uint32_t faces = 0;
    };
    struct Draw
    {
        std::shared_ptr<const Shape> shape;
        EffectBinding binding;
        bool emissive = false;
    };
    std::vector<EffectBinding> retained;
    struct Traffic
    {
        Record cars[BatchLimit*2];
        uint8_t batch[BatchLimit*2];
        Draw draws[16];
        uint32_t batches = 0;
        uint32_t count = 0, frame = 0;
    } traffic;
    struct Glows
    {
        float positions[BatchLimit*2][4];
        uint32_t colors[BatchLimit*2];
        std::array<float,2> extent[BatchLimit*2];
        uint8_t batch[BatchLimit*2];
        EffectBinding bindings[16];
        uint32_t batches = 0, count = 0, frame = 0;
    } glows;
    std::mutex guard;
    struct Counters
    {
        std::atomic<uint32_t> submitted{}, indexed{}, textured{}, supported{}, emitted{}, glowBatches{}, glowSprites{};
    } counters;
    std::atomic<uint32_t> installed{};

    std::string Report()
    {
        return std::format("distant hooks {} vehicle batches {} indexed {} textured {} supported {} emitted {} glow batches {} emitted {} ",
            installed.load(),counters.submitted.load(),counters.indexed.load(),counters.textured.load(),
            counters.supported.load(),counters.emitted.load(),counters.glowBatches.load(),counters.glowSprites.load());
    }

    bool Active()
    {
        return reflectionsEnabled.load(std::memory_order_relaxed) &&
            Protocol::IndependentCamera(Upscaler::RayReflectionView.load(std::memory_order_relaxed),disabledRaster.load(std::memory_order_relaxed));
    }

    thread_local Draw* capturing = nullptr;
    thread_local uint32_t modelIndex = 0;
    thread_local bool emissivePass = false;

    // The instanced draw uses a combined declaration and can bind write-only
    // buffers. Resolve the same drawable as the CE flush and copy its CPU
    // streams, as for other scene meshes. Never lock the live draw buffers.
    std::shared_ptr<const Shape> ReadShape(INT baseVertex, UINT first, UINT vertices, UINT start, UINT faces)
    {
        if (baseVertex || first || start || !vertices || vertices > 256 || !faces || faces > 64) return {};
        const auto base = SceneCEBase();
        if (!base || modelIndex >= 3) return {};
        const auto slot = Read<uint8_t>(base+0xc56400) ? 0x1390438u + 4u*modelIndex : 0x1397600u;
        const auto drawable = Read<uintptr_t>(base+slot);
        const auto lod = Read<uintptr_t>(drawable+0x40);
        const auto model = Read<uintptr_t>(Read<uintptr_t>(lod));
        const auto geometry = Read<uintptr_t>(Read<uintptr_t>(model+4));
        MeshSource source{};
        if (!geometry || GetMeshSource(geometry,0,source,false) != MeshStatus::Ready ||
            source.vertexCount != vertices || source.indexCount != faces*3 || !source.uvType) return {};
        uint16_t indices[64*3];
        static thread_local std::vector<uint8_t> data;
        data.resize(vertices*source.stride);
        if (!Copy(indices,source.indices,faces*3*sizeof(uint16_t)) ||
            !Copy(data.data(),source.vertices,data.size())) return {};
        auto mesh = std::make_shared<Shape>();
        for (UINT i=0; i<faces*3; ++i)
        {
            if (indices[i] >= vertices) return {};
            const auto* v = data.data()+indices[i]*source.stride;
            auto& corner = mesh->corners[i/3][i%3];
            std::memcpy(corner.Offset,v+source.positionOffset,12);
            for (float x : corner.Offset) if (!(std::abs(x) < 12.f)) return {};
            if (source.uvType == 2) std::memcpy(&corner.UV,v+source.uvOffset,4);
            else
            {
                float uv[2];
                std::memcpy(uv,v+source.uvOffset,8);
                if (!(std::abs(uv[0]) <= 64.f && std::abs(uv[1]) <= 64.f)) return {};
                corner.UV = PackHalf2(uv[0],uv[1]);
            }
            if ((corner.UV & 0x7c00u) == 0x7c00u || (corner.UV & 0x7c000000u) == 0x7c000000u) return {};
        }
        mesh->faces = faces;
        return mesh;
    }

    void ObserveDraw(IDirect3DDevice9* device, INT base, UINT first, UINT vertices, UINT start, UINT faces)
    {
        if (!capturing || capturing->shape) return;
        ++counters.indexed;
        auto* real = RageDirect3DDevice9::RealDevice(device);
        if (!real) return;
        auto texture = EffectTexture(real);
        if (!texture.d3d) return;
        ++counters.textured;
        if (auto shape = ReadShape(base,first,vertices,start,faces))
            *capturing = {std::move(shape),std::move(texture),emissivePass};
    }

    SafetyHookInline flush;
    void __cdecl CaptureBatch(const float* records, int* size, const float* right, const float* up, int model)
    {
        const uintptr_t base = SceneCEBase();
        const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        const auto count = Read<uint32_t>(uintptr_t(size));
        const bool capture = Active() && caller >= base+0x964970 && caller < base+0x966ce0 &&
            count && count <= BatchLimit && unsigned(model) < 3 && !capturing;
        Draw draw{};
        static thread_local std::vector<Record> copy;
        if (capture) copy.resize(count);
        if (capture && Copy(copy.data(),uintptr_t(records),count*sizeof(Record)))
        {
            modelIndex = uint32_t(model);
            emissivePass = caller >= base+0x966070;
            ++counters.submitted;
            capturing = &draw;
            RenderSkip::pInstanceDraw = &ObserveDraw;
        }
        flush.ccall<void>(records,size,right,up,model);
        if (capturing != &draw) return;
        RenderSkip::pInstanceDraw = nullptr;
        capturing = nullptr;
        if (!draw.shape) return;
        ++counters.supported;
        const auto frame = FrameHistory::Frame();
        std::lock_guard lock(guard);
        if (traffic.frame != frame)
        {
            for (uint32_t j=0; j<traffic.batches; ++j) traffic.draws[j] = {};
            traffic.frame = frame;
            traffic.count = traffic.batches = 0;
        }
        if (traffic.batches >= std::size(traffic.draws) || count > std::size(traffic.cars)-traffic.count) return;
        std::copy_n(copy.data(),count,traffic.cars+traffic.count);
        std::fill_n(traffic.batch+traffic.count,count,uint8_t(traffic.batches));
        traffic.draws[traffic.batches++] = std::move(draw);
        traffic.count += count;
    }

    SafetyHookInline flushGlows;
    thread_local EffectBinding* glowTexture = nullptr;
    void __cdecl CaptureGlows(const float* positions, const DWORD* colors, int* size, const float* right, const float* up)
    {
        const auto count = Read<uint32_t>(uintptr_t(size));
        if (!Active() || glowTexture || !count || count > BatchLimit)
        {
            flushGlows.ccall<void>(positions,colors,size,right,up);
            return;
        }
        ++counters.glowBatches;
        // The texture may be bound inside the flush. Read it on the first
        // actual draw, before any pass suppression, never from an earlier batch.
        struct Point { float xyz[4]; };
        static thread_local std::vector<Point> points;
        static thread_local std::vector<uint32_t> tints;
        points.resize(count);
        tints.resize(count);
        float x[3]{}, y[3]{};
        const bool copied = Copy(points.data(),uintptr_t(positions),count*sizeof(Point)) &&
            Copy(tints.data(),uintptr_t(colors),count*sizeof(uint32_t)) &&
            Copy(x,uintptr_t(right),sizeof(x)) && Copy(y,uintptr_t(up),sizeof(y));
        EffectBinding texture{};
        glowTexture = &texture;
        RenderSkip::pFirstBatchDraw = [](IDirect3DDevice9* device) {
            if (glowTexture) *glowTexture = EffectTexture(RageDirect3DDevice9::RealDevice(device));
        };
        flushGlows.ccall<void>(positions,colors,size,right,up);
        RenderSkip::pFirstBatchDraw = nullptr;
        glowTexture = nullptr;
        if (!copied || !texture.d3d) return;
        auto length = [](const float* a) { return std::sqrt(a[0]*a[0]+a[1]*a[1]+a[2]*a[2]); };
        const std::array<float,2> extent{length(x),length(y)};
        if (!(extent[0] > 0.01f && extent[0] <= 4.f && extent[1] > 0.01f && extent[1] <= 4.f)) return;
        const auto frame = FrameHistory::Frame();
        std::lock_guard lock(guard);
        if (glows.frame != frame)
        {
            for (uint32_t j=0; j<glows.batches; ++j) glows.bindings[j] = {};
            glows.frame = frame;
            glows.count = glows.batches = 0;
        }
        // Signs and traffic can use different textures in the same frame.
        // Keep the binding with each sprite and skip fully dark entries.
        uint32_t batch = 0;
        while (batch < glows.batches && glows.bindings[batch].d3d != texture.d3d) ++batch;
        if (batch == std::size(glows.bindings)) return;
        if (batch == glows.batches) glows.bindings[glows.batches++] = std::move(texture);
        for (uint32_t j=0; j<count && glows.count < std::size(glows.positions); ++j)
        {
            if (!(tints[j] >> 24) || !(tints[j] & 0x00ffffffu)) continue;
            const auto idx = glows.count++;
            glows.batch[idx] = uint8_t(batch);
            std::copy_n(points[j].xyz,4,glows.positions[idx]);
            glows.colors[idx] = tints[j];
            glows.extent[idx] = extent;
        }
    }

    void Install(uintptr_t base)
    {
        // SceneCEBase already checks the PE timestamp and image size. Reject
        // modified entries, including another mod's detour, independently.
        const auto vehicles = base+0x966ce0;
        if (Read<uint32_t>(vehicles) == 0x83ec8b55 && Read<uint32_t>(vehicles+4) == 0xec83f0e4 &&
            Read<uint32_t>(vehicles+8) == 0x8b575658 && Read<uint32_t>(vehicles+12) == 0x3f830c7d &&
            Read<uint32_t>(base+0x964970+8) == 0xaa8 && Read<uint32_t>(base+0x966070+8) == 0xab8)
        {
            flush = safetyhook::create_inline(reinterpret_cast<void*>(vehicles),CaptureBatch);
            if (flush) installed.fetch_or(1u);
        }
        const auto sprites = base+0x9670b0;
        if (Read<uint32_t>(sprites) == 0x83ec8b55 && Read<uint32_t>(sprites+4) == 0xec81f0e4 &&
            Read<uint32_t>(sprites+12) == 0x8b144d8b && Read<uint16_t>(sprites+16) == 0x1845)
        {
            flushGlows = safetyhook::create_inline(reinterpret_cast<void*>(sprites),CaptureGlows);
            if (flushGlows) installed.fetch_or(2u);
        }
    }

    bool ValidAxes(const Record& r)
    {
        for (int a=0; a<3; ++a)
            for (int b=a; b<3; ++b)
            {
                float dot = 0.f;
                for (int k=0; k<3; ++k) dot += r.axis[a][k]*r.axis[b][k];
                if (!(std::abs(dot-(a == b ? 1.f : 0.f)) < 0.05f)) return false;
            }
        return true;
    }

    void Append(const Protocol::FrameData& frame, uint32_t& used)
    {
        if (!link.shared || !Protocol::IndependentCamera(frame.Fx.Debug,currentRasterOptions)) return;
        const auto camera = MakePriorityCamera(frame);
        const auto stamp = FrameHistory::Frame();
        auto emit = [&](const Protocol::Billboard& b, const EffectBinding& binding) {
            link.shared->Billboards[used] = b;
            BindEffectTexture(used++,binding,true);
        };
        // Give nearby particles first claim on both the per-frame and tile budgets.
        using Rank = std::pair<float,uint32_t>;
        static std::vector<Rank> order;
        const auto select = [&](const auto& stream, auto position, uint32_t cap) {
            order.clear();
            if (stamp-stream.frame > 1u) return;
            for (uint32_t i=0; i<stream.count; ++i)
            {
                const auto* p = position(i);
                if (!p) continue;
                const float x=p[0], y=p[1], z=p[2];
                const Vector delta = Vector{x,y,z}-camera.eye;
                const float d2 = Dot(delta,delta);
                if (!(d2 > 85.f*85.f && d2 < 4500.f*4500.f)) continue;
                const WorldBox box{{x-4.f,y-4.f,z-4.f},{x+4.f,y+4.f,z+4.f}};
                if (camera.frustum.count && !box.Intersects(camera.frustum)) continue;
                order.emplace_back(d2,i);
            }
            const auto admitted = (std::min)(size_t(cap),order.size());
            std::partial_sort(order.begin(),order.begin()+admitted,order.end());
            order.resize(admitted);
        };
        std::lock_guard lock(guard);
        // Reserve only visible glows. A long street can fill the entire
        // buffer with body triangles before any headlights are submitted.
        select(glows,[](uint32_t i){ return glows.positions[i]; },384);
        static std::vector<Rank> glowOrder;
        glowOrder.swap(order);
        static_assert(Protocol::MaxBillboards >= 384);
        const auto bodyLimit = Protocol::MaxBillboards - uint32_t(glowOrder.size());
        select(traffic,[](uint32_t i) -> const float* {
            const auto& car = traffic.cars[i];
            return car.tint[3] > 0.f ? car.position : nullptr;
        },160);
        for (const auto& entry : order)
        {
            const auto& draw = traffic.draws[traffic.batch[entry.second]];
            const auto& shape = *draw.shape;
            if (used+shape.faces > bodyLimit) continue;
            const auto& r = traffic.cars[entry.second];
            if (!ValidAxes(r) || !std::ranges::all_of(r.tint,[](float x){ return std::isfinite(x); })) continue;
            const float fade = std::clamp(r.tint[3],0.f,1.f);
            if (fade <= 0.f) continue;
            ++counters.emitted;
            Protocol::Billboard b{};
            namespace B = Protocol::BillboardFlags;
            b.Flags = B::Triangle | B::RequireTexture | (draw.emissive ? B::Atmospheric : B::Lit | B::SurfaceLighting);
            b.Opacity = draw.emissive ? fade : -fade;
            std::fill_n(b.Colors,3,UINT32_MAX);
            for (int k=0; k<3; ++k) b.Color[k] = std::clamp(r.tint[k],0.f,1.f);
            for (UINT f=0; f<shape.faces; ++f)
            {
                float center[3]{};
                for (int j=0; j<3; ++j)
                {
                    const auto& src = shape.corners[f][j];
                    auto& dest = b.Corners[j];
                    dest.UV = src.UV;
                    for (int k=0; k<3; ++k)
                    {
                        const float x = src.Offset[0]*r.axis[0][k]+src.Offset[1]*r.axis[1][k]+src.Offset[2]*r.axis[2][k];
                        dest.Offset[k] = x;
                        center[k] += x/3.f;
                    }
                }
                // Tile depth sorting uses the sphere centre. Keep distinct
                // depths for the front and back faces of the same model.
                for (int k=0; k<3; ++k) b.Position[k] = r.position[k]+center[k];
                float bound = 0.f;
                for (auto& corner : b.Corners)
                {
                    float r2 = 0.f;
                    for (int k=0; k<3; ++k)
                    {
                        corner.Offset[k] -= center[k];
                        r2 += corner.Offset[k]*corner.Offset[k];
                    }
                    bound = (std::max)(bound,r2);
                }
                b.Radius = std::sqrt(bound);
                emit(b,draw.binding);
            }
        }
        for (uint32_t j=0; j<traffic.batches; ++j)
        {
            retained.push_back(std::move(traffic.draws[j].binding));
            traffic.draws[j] = {};
        }
        traffic.count = traffic.batches = 0;
        for (const auto& entry : glowOrder)
        {
            if (used >= Protocol::MaxBillboards) break;
            const auto i = entry.second, argb = glows.colors[i];
            if (!(argb >> 24)) continue;
            Protocol::Billboard b{};
            std::copy_n(glows.positions[i],3,b.Position);
            for (int k=0; k<3; ++k) b.Color[k] = float((argb >> (16-8*k)) & 255u)/255.f;
            // Spread subpixel lights over a small angular footprint while
            // conserving projected energy as the sprite grows.
            const auto& extent = glows.extent[i];
            const float scale = (std::max)(1.f,0.001f*std::sqrt(entry.first)/(std::max)(extent[0],extent[1]));
            b.Size[0] = extent[0]*scale;
            b.Size[1] = extent[1]*scale;
            b.Radius = std::sqrt(b.Size[0]*b.Size[0]+b.Size[1]*b.Size[1]);
            b.Opacity = float(argb >> 24)/(255.f*scale*scale);
            b.UvMax[0] = b.UvMax[1] = 1.f;
            b.Flags = Protocol::BillboardFlags::RequireTexture | Protocol::BillboardFlags::Atmospheric;
            emit(b,glows.bindings[glows.batch[i]]);
            ++counters.glowSprites;
        }
        for (uint32_t j=0; j<glows.batches; ++j)
            retained.push_back(std::move(glows.bindings[j]));
        glows.count = glows.batches = 0;
    }
}
