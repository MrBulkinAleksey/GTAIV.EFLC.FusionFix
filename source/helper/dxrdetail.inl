// Private members of Scene. Page BLAS use a separate ID space and compute
// queue. Only the scene queue uploads attributes and publishes instances.
struct DetailBatch
{
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList4> list;
    ComPtr<ID3D12Fence> fence;
    std::vector<ComPtr<ID3D12Resource>> retained;
    uint64_t serial=0;
    bool failed=false,opened=false;
    bool Ready() const { return !serial || (fence && fence->GetCompletedValue()>=serial); }
    void Drain()
    {
        if (!Ready())
        {
            HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if (done && SUCCEEDED(fence->SetEventOnCompletion(serial,done)))
                WaitForSingleObject(done,INFINITE);
            else while (!Ready()) Sleep(1);
            if (done) CloseHandle(done);
        }
        retained.clear();
    }
    bool Begin(ID3D12Device5* dev)
    {
        if (opened) return true;
        if (failed || !Ready()) return false;
        failed=true;
        retained.clear();
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type=D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (!queue && FAILED(dev->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)))) return false;
        if (!fence && FAILED(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
        if (!allocator && FAILED(dev->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&allocator)))) return false;
        if (FAILED(allocator->Reset())) return false;
        if (list)
        {
            if (FAILED(list->Reset(allocator.Get(),nullptr))) return false;
        }
        else if (FAILED(dev->CreateCommandList(0,desc.Type,allocator.Get(),nullptr,IID_PPV_ARGS(&list)))) return false;
        failed=false;
        opened=true;
        return true;
    }
    void Submit()
    {
        if (!opened) return;
        opened=false;
        D3D12_RESOURCE_BARRIER ready{};
        ready.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1,&ready);
        Check(list->Close(),"close geometry page batch");
        ID3D12CommandList* batch[]={list.Get()};
        queue->ExecuteCommandLists(1,batch);
        Check(queue->Signal(fence.Get(),serial+1),"signal geometry page batch");
        ++serial;
    }
};
struct PageSlot
{
    uint64_t id[3]{};
    uint32_t cost[3]{};
    unsigned last=0;
    float peak=-1.f;
    uint64_t Estimate(unsigned level) const
    {
        // Learn exact adapter-specific BLAS sizes from the prebuild query.
        return cost[level] ? cost[level] : Protocol::BlasAlignment+(level==2?32768u:8192u);
    }
    uint32_t touched=0;
    std::shared_ptr<Protocol::Detail::Ticket> pending;
    unsigned requested=0,failed=0;
};
struct DetailAsset
{
    std::shared_ptr<Protocol::Detail::Asset> asset;
    std::vector<PageSlot> slots;
    uint32_t seen=0,selected=0;
    std::vector<unsigned> target;
    uint32_t feedbackTick=0;
    unsigned priority=0;
    uint32_t lastForeground=0;
};
struct DetailCover
{
    std::vector<uint64_t> ids;
    bool displaced;
    uint64_t parent;
    unsigned priority;
    float transform[3][4];
};
struct DetailState
{
    // Relative to the static suffix. A change to the dynamic prefix alone
    // must not move the selection to a different placement.
    std::map<unsigned,DetailCover> stable;
    Protocol::Detail::V anchor{},direction{};
    float focal=0;
    uint32_t selectedAt=0,mode=0;
    unsigned held=0;
    DetailBatch batch;
    std::unordered_map<uint64_t,Bottom> pages;
    std::unordered_map<uint64_t,DetailAsset> assets;
    std::unique_ptr<Protocol::Detail::Stream> stream;
    Protocol::Detail::View view;
    mutable Protocol::Detail::Feedback feedback;
    mutable float halfHeight=540.f;
    std::vector<Protocol::Instance> expanded;
    std::vector<uint8_t> roles;
    std::vector<std::pair<unsigned,uint64_t>> layout,previousLayout;
    uint32_t dynamic=0;
    uint64_t clock=0,nextId=0,bytes=0,sourceBytes=0;
    unsigned active=0,waiting=0,tickets=0,deferred=0;
    unsigned levels[3]{},original=0,triangles=0,shifted=0;
    struct Distribution
    {
        unsigned candidates=0, ranked=0, requests=0, builds=0, reduced=0;
        unsigned objects[5]{}, source[5]{}, shown[5]{}, lod[3]{};
        unsigned materialIn[8]{}, materialOut[8]{};
    } distribution;
    float peak=0;
    uint64_t reclaim=0;
    bool hidden=false;
    bool disabled=false;
    ~DetailState() { batch.Drain(); }
} detail;

const Protocol::Instance* sceneInput=nullptr;

static bool DetailCandidate(const Protocol::Instance& item)
{
    namespace F=Protocol::InstanceFlags;
    namespace S=Protocol::SurfaceFlags;
    return item.CameraVisible() && !item.ResidencyOnly() && !item.PlanarReflector() &&
        !item.EmitterCover() && !Protocol::ClosedMedium(item) &&
        !(item.Flags&(F::ThinTransmissive|F::ThinGlass|F::Layer|F::Emissive|F::EmissiveOnly|
            F::DynamicSkinned|F::GroundCover|F::Strands|F::CutoutGrid|F::ThinSubsurface)) &&
        !(item.Surface&(S::Skin|S::DamageWeights|S::LodTransition|S::PbrMaps));
}

static float DetailHeight(uint32_t profile,Protocol::Detail::V uv)
{
    if (!profile || profile>SurfaceAtlas::Count) return 0.f;
    // The existing atlas carries normalized contrast, not metric heights.
    // Use its low-frequency relief with small explicit amplitudes in metres.
    static const auto atlas=[]{
        std::vector<uint32_t> data(SurfaceAtlas::SliceWords*SurfaceAtlas::Count);
        for (unsigned i=0;i<SurfaceAtlas::Count;++i)
            SurfaceAtlas::Generate(i,data.data()+i*SurfaceAtlas::SliceWords);
        return data;
    }();
    constexpr float amplitude[]={0.003f,0.002f,0.006f,0.004f};
    const auto x=unsigned(int(std::floor(uv.x*256.f)))&63u;
    const auto y=unsigned(int(std::floor(uv.y*256.f)))&63u;
    auto packed=atlas[(profile-1)*SurfaceAtlas::SliceWords+65536+16384+y*64+x];
    return (float(packed>>24)/127.5f-1.f)*amplitude[profile-1];
}

bool StartDetail()
{
    if (detail.disabled) return false;
    if (detail.stream) return true;
    try
    {
        std::filesystem::path path;
        wchar_t folder[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr,CSIDL_LOCAL_APPDATA,nullptr,SHGFP_TYPE_CURRENT,folder)))
            path=std::filesystem::path(folder)/L"RenderScene"/L"Geometry-v1";
        detail.stream=std::make_unique<Protocol::Detail::Stream>(path,DetailHeight);
        return true;
    }
    catch (...) { detail.disabled=true; return false; }
}

// Reconstruct the original per-vertex streams from retained raster data.
// This works after the publisher has forgotten the original upload packet.
static bool DetailSource(const Bottom& b,const Protocol::Instance& item,Protocol::Detail::Source& out)
{
    namespace G=Protocol::GeometryFlags;
    namespace S=Protocol::SurfaceFlags;
    if (!b.rasterOffset || b.dynamic || b.cutout || b.emissive || b.storefront ||
        b.indices>3*Protocol::Detail::FacesPerPage*Protocol::Detail::MaxPages || b.vertices>65536) return false;
    const auto first=b.rasterOffset-b.NormalWords();
    const auto positionWords=b.vertices*3u;
    if (size_t(first)+positionWords+b.indices>b.uvs.size()) return false;
    out.mesh={0,b.vertices,b.indices,b.sourceFlags,0};
    const uint32_t profile=(item.Surface&S::Pbr) ? (item.Reserved>>24)&7u : 0u;
    out.profile=profile<=4 ? profile : 0u;
    if (item.Surface&S::SecondUV)
        out.auxiliary=item.VertexTint()?Protocol::Detail::Auxiliary::UV10Rgb4:Protocol::Detail::Auxiliary::SecondUV;
    out.bevel=(item.Flags&Protocol::InstanceFlags::DynamicRigid)?0.002f:
        (item.Flags&(Protocol::InstanceFlags::Masonry|Protocol::InstanceFlags::Pavement))?0.009f:0.005f;
    out.words.resize(size_t(Protocol::GeometryPayload(out.mesh)/4));
    auto* dst=out.words.data();
    std::copy_n(b.uvs.data()+first,positionWords+b.indices,dst);
    const auto* indices=dst+positionWords;
    unsigned base=positionWords+b.indices;
    auto unpack=[&](uint32_t flag,uint32_t offset){
        if (!(out.mesh.Flags&flag)) return true;
        if (size_t(offset)+b.indices>b.uvs.size()) return false;
        for (uint32_t j=0;j<b.indices;++j)
        {
            if (indices[j]>=b.vertices) return false;
            dst[base+indices[j]]=b.uvs[offset+j];
        }
        base+=b.vertices;
        return true;
    };
    const auto uv=b.indices/3;
    return unpack(G::HasUvs,uv) && unpack(G::HasColors,uv+b.indices) && unpack(G::HasNormals,uv+b.smoothOffset);
}

void ForgetDetailAsset(uint64_t id)
{
    if (auto node=detail.assets.extract(id))
    {
        detail.sourceBytes-=node.mapped().asset->src.words.size()*4ull;
        for (auto& slot:node.mapped().slots) if (slot.pending) --detail.tickets;
    }
}

bool TrimDetail()
{
    if (detail.pages.empty() && detail.assets.empty()) return false;
    bool removed=false;
    auto completed=detail.batch.fence?detail.batch.fence->GetCompletedValue():0;
    // Only retire stale variants. The previous packet identified all
    // admitted targets and the bytes still needed for their missing pages.
    std::vector<std::pair<uint32_t,uint64_t>> stale;
    for (const auto& [id,page]:detail.pages)
    {
        const auto age=buildTick-page.requestedAt;
        if (page.availableAfter<=completed && (pressure || age>=90u || (detail.reclaim && age>1u)))
            stale.emplace_back(age,id);
    }
    std::sort(stale.rbegin(),stale.rend());
    for (auto [age,id]:stale)
    {
        if (!pressure && age<90u && !detail.reclaim) break;
        auto it=detail.pages.find(id);
        auto& page=it->second;
        detail.reclaim-=(std::min)(detail.reclaim,page.bytes);
        RetireResource(std::move(page.result));
        FreeWords(page.triangleOffset,page.Words());
        detail.bytes-=page.bytes;
        residentBytes-=page.bytes;
        detail.pages.erase(it);
        removed=true;
    }
    for (auto it=detail.assets.begin();it!=detail.assets.end();)
    {
        const auto& asset=it->second;
        // An unchanged mesh only needs a negative result on its parent.
        // Release source storage so flat scenery cannot fill the asset cache.
        if (asset.asset->ready.load(std::memory_order_acquire) && asset.asset->bounds.empty())
        {
            if (auto base=bottoms.find(it->first);base!=bottoms.end()) base->second.flatDetail=true;
        }
        else if (buildTick-asset.seen<120u)
        {
            for (auto& slot:it->second.slots)
                if (slot.pending && buildTick-slot.touched>1u)
                {
                    slot.pending.reset();
                    --detail.tickets;
                }
            ++it;
            continue;
        }
        auto id=it->first;
        ++it;
        ForgetDetailAsset(id);
    }
    return removed;
}

void ResetDetail()
{
    detail.batch.Drain();
    detail.pages.clear();
    detail.assets.clear();
    detail.expanded.clear();
    detail.roles.clear();
    detail.layout.clear();
    detail.previousLayout.clear();
    detail.stable.clear();
    detail.selectedAt=detail.held=0;
    detail.sourceBytes=detail.bytes=detail.reclaim=0;
    detail.view={};
    detail.feedback={};
    detail.clock=0;
    detail.active=detail.waiting=detail.tickets=0;
    detail.hidden=false;
}


// Schedule only visible, recently hit or predicted regions. A placement
// switches atomically from its parent to a complete cover of child pages.
void PrepareDetail(std::vector<Bottom*>& added)
{
    namespace D=Protocol::Detail;
    const auto& frame=shared->Frame;
    const auto total=shared->InstanceCount;
    detail.previousLayout.swap(detail.layout);
    detail.layout.clear();
    detail.dynamic=shared->DynamicCount;
    detail.held=0;
    const auto previousPages=detail.active;
    detail.active=detail.waiting=detail.deferred=detail.original=detail.triangles=0;
    auto& distribution=detail.distribution;
    distribution={};
    detail.levels[0]=detail.levels[1]=detail.levels[2]=0;
    detail.peak=0;
    detail.shifted=0;
    detail.reclaim=0;
    detail.hidden=false;
    detail.expanded.clear();
    detail.roles.clear();
    if (!(sceneEpoch&Protocol::DetailEpoch) || pressure || detail.batch.failed ||
        total>=Protocol::MaxInstances || !StartDetail()) return;
    auto now=GetTickCount64();
    const auto* eye=frame.EyePosition;
    const auto* row=frame.WorldToClip[1];
    detail.view.Update({eye[0],eye[1],eye[2]},float(now-detail.clock)*0.001f,
        detail.halfHeight*D::Length({row[0],row[1],row[2]}),(frame.Flags&Protocol::ReflectionFlags::ResetCache)!=0);
    detail.clock=now;
    if (!detail.view.valid) return;
    detail.stream->Predict(D::Cell(detail.view.ahead));
    const auto cell=D::Cell(detail.view.eye);
    const auto completed=detail.batch.fence?detail.batch.fence->GetCompletedValue():0;
    const auto* axis=frame.WorldToClip[3];
    const D::V direction{axis[0],axis[1],axis[2]};
    const bool pin=(RasterDisabled()&Protocol::RasterDisable::PinDetail)!=0;
    const bool stable=!(RasterDisabled()&Protocol::RasterDisable::DetailHold);
    const auto room=(std::min)(size_t(1024),Protocol::MaxInstances-total);
    const uint64_t world=(uint64_t(blasBudgetMiB)<<20)-Protocol::StorefrontBlasBudgetBytes;
    const uint64_t budget=D::PageBudget(world,residentBytes-residentStorefrontBytes-detail.bytes);
    D::CoverBudget admission{budget,room};
    std::map<unsigned,DetailCover> covers;
    // Keep an admitted cover for a short interval. Never extend its lifetime
    // through eviction, a cut, an asset replacement or a visibility change.
    bool hold=stable && !detail.stable.empty() && detail.mode==frame.Fx.Debug &&
        !(frame.Flags&Protocol::ReflectionFlags::ResetCache) &&
        (pin || (previousPages>=64 && buildTick-detail.selectedAt<12u)) && detail.bytes<=budget &&
        D::Length(detail.view.eye-detail.anchor)<0.40f &&
        D::Length(direction-detail.direction)<0.09f &&
        std::abs(detail.view.focal-detail.focal)<0.015f*detail.focal;
    if (hold)
    {
        std::unordered_set<uint64_t> charged;
        for (const auto& [relative,cover]:detail.stable)
        {
            const unsigned i=shared->DynamicCount+relative;
            if (i>=total) { hold=false; break; }
            const auto& item=shared->Instances[i];
            if (item.Id!=cover.parent || !DetailCandidate(item) || !bottoms.contains(item.Id) ||
                std::memcmp(cover.transform,item.Transform,sizeof(cover.transform)))
            { hold=false; break; }
            uint64_t bytes=0;
            for (auto id:cover.ids)
            {
                auto p=detail.pages.find(id);
                if (p==detail.pages.end() || p->second.availableAfter>completed) { hold=false; break; }
                if (charged.insert(id).second) bytes+=p->second.bytes;
            }
            if (!hold || !admission.Reserve(bytes,cover.ids.size())) { hold=false; break; }
            covers.emplace(i,cover);
        }
    }
    if (!hold)
    {
        covers.clear();
        admission={budget,room};
        detail.stable.clear();
        detail.selectedAt=buildTick;
        detail.anchor=detail.view.eye;
        detail.direction=direction;
        detail.focal=detail.view.focal;
        detail.mode=frame.Fx.Debug;
    }
    else
    {
        detail.held=unsigned(covers.size());
        for (const auto& [i,cover]:covers)
        {
            auto a=detail.assets.find(cover.parent);
            if (a!=detail.assets.end())
            {
                a->second.seen=buildTick;
                for (auto& slot:a->second.slots) slot.touched=buildTick;
            }
            for (auto id:cover.ids) detail.pages.at(id).requestedAt=buildTick;
        }
    }
    struct Candidate { float rank; unsigned index,feedback; };
    std::vector<Candidate> candidates;
    for (unsigned i=0;i<total;++i)
    {
        const auto& item=shared->Instances[i];
        if (!item.CameraVisible() && !item.ResidencyOnly()) detail.hidden=true;
        if ((hold && i>=shared->DynamicCount) || !DetailCandidate(item)) continue;
        auto found=bottoms.find(item.Id);
        if (found==bottoms.end()) continue;
        const auto& b=found->second;
        if (b.flatDetail || !b.rasterOffset || b.dynamic || b.cutout || b.emissive || b.storefront ||
            b.indices>3*D::FacesPerPage*D::MaxPages || b.vertices>65536) continue;
        D::V a{b.bounds[0][0],b.bounds[0][1],b.bounds[0][2]};
        D::V z{b.bounds[1][0],b.bounds[1][1],b.bounds[1][2]};
        const auto p=D::World(item,(a+z)*0.5f);
        const float radius=D::Length(z-a)*0.5f*D::Scale(item);
        const auto d=detail.view.Distance(p,radius);
        if (!(d<36.f)) continue;
        auto priority=detail.feedback.Priority(b.triangleOffset);
        bool recent=false;
        if (auto asset=detail.assets.find(item.Id);asset!=detail.assets.end())
        {
            auto& entry=asset->second;
            recent=buildTick-entry.selected==1u;
            // A covered parent may no longer be present in the camera TLAS.
            if (entry.feedbackTick!=buildTick)
            {
                for (const auto& slot:entry.slots)
                {
                    if (priority==4) break;
                    if (auto old=detail.pages.find(slot.id[slot.last]);old!=detail.pages.end())
                        priority=(std::max)(priority,detail.feedback.Priority(old->second.triangleOffset));
                }
                entry.feedbackTick=buildTick;
                entry.priority=priority;
                if (priority>=3) entry.lastForeground=buildTick;
            }
            priority=entry.priority;
        }
        const auto* forward=frame.WorldToClip[3];
        const bool behind=D::Dot(p-detail.view.eye,{forward[0],forward[1],forward[2]}) < -radius;
        const float sizePenalty=(std::min)(3.f,float(b.indices)/(3.f*D::FacesPerPage*16.f));
        candidates.push_back({d+(behind?8.f:0.f)+sizePenalty-2.f*float(priority)-(recent?0.75f:0.f),i,priority});
    }
    const size_t count=(std::min)(candidates.size(),size_t(256));
    std::partial_sort(candidates.begin(),candidates.begin()+count,candidates.end(),[](auto a,auto b){
        return a.rank!=b.rank ? a.rank<b.rank : a.index<b.index;
    });
    distribution.candidates=unsigned(candidates.size());
    distribution.ranked=unsigned(count);
    auto& requests=distribution.requests;
    auto& builds=distribution.builds;
    unsigned layouts=0;
    uint64_t missing=0;
    for (size_t j=0;j<count;++j)
    {
        const auto i=candidates[j].index,priority=candidates[j].feedback;
        const auto& instance=shared->Instances[i];
        auto found=detail.assets.find(instance.Id);
        if (found==detail.assets.end())
        {
            if (layouts>=6 || detail.sourceBytes>=48ull<<20 || detail.assets.size()>=768) continue;
            auto asset=std::make_shared<D::Asset>();
            if (!DetailSource(bottoms.at(instance.Id),instance,asset->src) ||
                !detail.stream->Request(asset,{},0,0,i>=shared->DynamicCount?cell:0)) continue;
            ++layouts;
            detail.sourceBytes+=asset->src.words.size()*4ull;
            found=detail.assets.emplace(instance.Id,DetailAsset{asset,{},buildTick}).first;
        }
        auto& entry=found->second;
        entry.seen=buildTick;
        auto& asset=entry.asset;
        if (!asset->ready.load(std::memory_order_acquire)) { ++detail.waiting; continue; }
        if (asset->bounds.empty()) continue;
        if (entry.slots.empty()) entry.slots.resize(asset->bounds.size());
        std::vector<unsigned> levels;
        bool refine=false;
        const bool preserve=priority>=3 || (entry.lastForeground && buildTick-entry.lastForeground<=6);
        const bool hybridStatic=frame.Fx.Debug==21u && i>=shared->DynamicCount && !preserve &&
            !(instance.Flags&(Protocol::InstanceFlags::DynamicRigid|Protocol::InstanceFlags::Clearcoat));
        for (unsigned p=0;p<entry.slots.size();++p)
        {
            auto& slot=entry.slots[p];
            const auto& bounds=asset->bounds[p];
            unsigned level=detail.view.Level(instance,bounds,priority,slot.last,hybridStatic,slot.peak,&distribution.reduced);
            while (level && (slot.failed&(1u<<level))) --level;
            if (level==1 && !bounds.bands) level=0;
            if (!level && (slot.failed&1u)) { refine=false; break; }
            levels.push_back(level);
            refine|=level!=0;
        }
        if (!refine) continue;
        // The highest ranked placement selects a shared mesh's variants.
        // Reserve all pages up front, including unchanged parts of the cover.
        const bool first=entry.selected!=buildTick;
        uint64_t charge=0;
        if (first)
            for (size_t p=0;p<levels.size();++p) charge+=entry.slots[p].Estimate(levels[p]);
        if (!admission.Reserve(charge,levels.size())) { ++detail.deferred; continue; }
        if (first)
        {
            entry.selected=buildTick;
            entry.target=std::move(levels);
        }
        std::vector<uint64_t> cover;
        bool useful=false,displaced=false;
        for (unsigned p=0;p<entry.slots.size();++p)
        {
            auto& slot=entry.slots[p];
            slot.touched=buildTick;
            const unsigned want=entry.target[p];
            if (slot.pending && slot.requested!=want)
            {
                slot.pending.reset();
                --detail.tickets;
            }
            if (first && slot.pending && slot.pending->ready.load(std::memory_order_acquire) && builds<6)
            {
                auto& page=slot.pending->page;
                if (!page.mesh.Vertices)
                {
                    slot.failed|=1u<<slot.requested;
                    --detail.tickets;
                    slot.pending.reset();
                }
                else if (detail.batch.Begin(device.Get()))
                {
                    uint32_t bytes=0;
                    auto& id=slot.id[slot.requested];
                    if (!id) id=~++detail.nextId;
                    page.mesh.Id=id;
                    MeshUpload upload{page.mesh,reinterpret_cast<const uint8_t*>(page.words.data())};
                    bool built=false;
                    try { built=BuildBottom(upload,bytes,true); }
                    catch (const std::runtime_error&)
                    {
                        // Allocation of optional scratch or a page failed. The
                        // original BLAS is still resident and safe to use.
                        detail.disabled=true;
                        detail.batch.Submit();
                        detail.active=0;
                        return;
                    }
                    if (bytes!=UINT32_MAX && bytes) slot.cost[want]=bytes;
                    if (built)
                    {
                        auto& gpu=detail.pages.at(id);
                        gpu.detailLevel=want;
                        gpu.deviation=page.deviation;
                        if (want==2) slot.peak=page.deviation;
                        added.push_back(&gpu);
                    }
                    else if (!bytes || bytes==UINT32_MAX) slot.failed|=1u<<want;
                    // Reconsider a rejected cover with the measured cost next packet.
                    --detail.tickets;
                    slot.pending.reset();
                    ++builds;
                }
            }
            auto resident=[&](unsigned lod) {
                auto gpu=detail.pages.find(slot.id[lod]);
                if (gpu==detail.pages.end()) return false;
                if (lod==want) gpu->second.requestedAt=buildTick;
                return gpu->second.availableAfter<=completed;
            };
            unsigned shown=want;
            if (!resident(want))
            {
                const bool absent=!detail.pages.contains(slot.id[want]);
                if (first)
                {
                    ++detail.waiting;
                    if (absent) missing+=slot.Estimate(want);
                }
                if (first && !slot.pending && detail.tickets<96 && absent && !(slot.failed&(1u<<want)) &&
                    detail.bytes+slot.Estimate(want)<=budget && requests<12)
                {
                    auto ticket=std::make_shared<D::Ticket>();
                    if (detail.stream->Request(asset,ticket,p,want,i>=shared->DynamicCount?cell:0))
                    {
                        slot.requested=want;
                        ++detail.tickets;
                        slot.pending=std::move(ticket);
                        ++requests;
                    }
                }
                shown=slot.last;
                if (!resident(shown)) continue;
            }
            slot.last=shown;
            useful|=shown!=0;
            displaced|=shown==2 && detail.pages.at(slot.id[shown]).deviation>0.f;
            cover.push_back(slot.id[shown]);
        }
        if (useful && cover.size()==entry.slots.size())
        {
            DetailCover selection{std::move(cover),displaced,instance.Id,priority,{}};
            std::memcpy(selection.transform,instance.Transform,sizeof(selection.transform));
            if (stable && i>=shared->DynamicCount)
                detail.stable.emplace(i-shared->DynamicCount,selection);
            covers.emplace(i,std::move(selection));
        }
    }
    for (const auto& [i,selected]:covers)
    {
        const auto& instance=shared->Instances[i];
        const auto& cover=selected.ids;
        const auto priority=selected.priority;
        for (auto id:cover) detail.pages.at(id).requestedAt=buildTick;
        const unsigned sourceTriangles=bottoms.at(instance.Id).indices/3;
        namespace Flags=Protocol::InstanceFlags;
        const auto flags=instance.Flags;
        const unsigned material=flags&Flags::Clearcoat ? 0u : flags&Flags::Metal ? 1u :
            flags&Flags::Masonry ? 2u : flags&Flags::Pavement ? 3u : flags&Flags::Fabric ? 4u :
            flags&Flags::Plastic ? 5u : flags&Flags::StaticArchitecture ? 6u : 7u;
        distribution.materialIn[material]+=sourceTriangles;
        detail.original+=sourceTriangles;
        ++distribution.objects[priority];
        distribution.source[priority]+=sourceTriangles;
        const float scale=D::Scale(instance);
        for (auto id:cover)
        {
            const auto& gpu=detail.pages.at(id);
            ++detail.levels[gpu.detailLevel];
            const float deviation=gpu.deviation*scale;
            detail.peak=(std::max)(detail.peak,deviation);
            if (deviation>=0.001f) ++detail.shifted;
            detail.triangles+=gpu.indices/3;
            distribution.shown[priority]+=gpu.indices/3;
            distribution.materialOut[material]+=gpu.indices/3;
            distribution.lod[gpu.detailLevel]+=gpu.indices/3;
        }
        detail.active+=unsigned(cover.size());
    }
    if (detail.bytes+missing>budget) detail.reclaim=detail.bytes+missing-budget;
    detail.batch.Submit();
    if (!detail.active) return;
    detail.expanded.reserve(total+detail.active);
    detail.roles.reserve(total+detail.active);
    auto next=covers.begin();
    for (unsigned i=0;i<total;++i)
    {
        const auto& original=shared->Instances[i];
        const bool covered=next!=covers.end() && next->first==i;
        // A ray starting on a displaced surface could immediately hit its
        // old parent. Share its cover with shadow and indirect rays. Normal
        // bands alone are coplanar and can keep the cheap world parent.
        if (!covered || !next->second.displaced)
        {
            detail.expanded.push_back(original);
            detail.roles.push_back(0);
            if (!covered) continue;
            detail.expanded.back().SetCameraVisible(false);
            detail.roles.back()=3; // unchanged ray parent behind camera-only pages
        }
        else if (i<shared->DynamicCount) --detail.dynamic;
        for (auto id:next->second.ids)
        {
            auto& patch=detail.expanded.emplace_back(original);
            patch.Id=id;
            detail.roles.push_back(next->second.displaced?2:1);
            detail.layout.emplace_back(i,id);
            if (i<shared->DynamicCount) ++detail.dynamic;
        }
        ++next;
    }
}
