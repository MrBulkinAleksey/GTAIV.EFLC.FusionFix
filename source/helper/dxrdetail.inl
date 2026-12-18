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
struct DetailVariant
{
    uint64_t id=0;
    uint32_t cost=0, touched=0;
    float deviation=0;
    bool failed=false;
    std::shared_ptr<Protocol::Detail::Ticket> pending;
    uint64_t Estimate(unsigned level) const
    {
        return cost ? cost : Protocol::BlasAlignment+(level>=2?32768u:8192u);
    }
};
struct PageSlot
{
    DetailVariant variants[3];
    float peak=-1.f;
};
struct DetailAsset
{
    std::shared_ptr<Protocol::Detail::Asset> asset;
    std::vector<PageSlot> slots; // Last slot holds the three whole-mesh reductions.
    uint32_t seen=0;
};
struct DetailHistory
{
    uint64_t source=0;
    std::vector<unsigned> levels;
    std::vector<uint64_t> ids;
    uint32_t tick=0,foreground=0;
};
struct DetailCover
{
    std::vector<uint64_t> ids;
    bool displaced;
    uint64_t parent;
    unsigned priority;
    float transform[3][4];
    unsigned hidden=0;
};
struct DetailState
{
    // Relative to the static suffix. A change to the dynamic prefix alone
    // must not move the selection to a different placement.
    std::map<unsigned,DetailCover> stable;
    // Relative indices are hints only. Re-evaluate the current placement
    // and its visibility before accepting a pending static reduction.
    std::vector<unsigned> pendingStatic;
    Protocol::Detail::V anchor{},direction{};
    float focal=0;
    uint32_t selectedAt=0,mode=0;
    unsigned held=0;
    DetailBatch batch;
    std::unordered_map<uint64_t,Bottom> pages;
    std::unordered_map<uint64_t,DetailAsset> assets;
    std::unordered_map<uint64_t,uint64_t> aliases;
    std::unordered_map<uint64_t,DetailHistory> history;
    std::vector<uint64_t> keys;
    mutable Protocol::Detail::DetailControl control;
    mutable uint32_t feedbackFrame=0;
    uint64_t budget=0;
    unsigned tlas=0;
    float heldScale=1;
    std::unique_ptr<Protocol::Detail::Stream> stream;
    Protocol::Detail::View view;
    mutable Protocol::Detail::Feedback feedback;
    mutable float halfHeight=540.f;
    std::vector<Protocol::Instance> expanded;
    std::vector<uint8_t> roles;
    std::vector<std::pair<unsigned,uint64_t>> layout,previousLayout;
    uint32_t dynamic=0;
    uint64_t clock=0,nextId=0,bytes=0,sourceBytes=0;
    unsigned active=0,waiting=0,tickets=0,coarseTickets=0,deferred=0;
    unsigned evicted=0,expired=0;
    unsigned levels[6]{},original=0,triangles=0,shifted=0;
    struct Distribution
    {
        unsigned candidates=0, ranked=0, requests=0, builds=0, reduced=0;
        unsigned coarseCandidates=0,coarseRanked=0,coarseRequests=0,coarseBuilds=0;
        unsigned heldScan=0,layoutLimit=0,sourceLimit=0,layoutWait=0,sourceFailed=0;
        unsigned admissionLimit=0,requestLimit=0,ticketLimit=0,workerLimit=0,memoryLimit=0;
        unsigned buildLimit=0,fenceWait=0,failedPage=0,deviation=0,exhausted=0;
        unsigned objects[5]{}, source[5]{}, shown[5]{}, lod[6]{};
        unsigned occluded=0, outside=0, shared=0, cached=0, fallbacks=0, rejected=0;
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

void ReleaseDetailTicket(DetailVariant& variant)
{
    if (!variant.pending) return;
    if (variant.pending->coarse) --detail.coarseTickets;
    --detail.tickets;
    variant.pending.reset();
}

void ForgetDetailAsset(uint64_t id)
{
    if (auto node=detail.assets.extract(id))
    {
        detail.sourceBytes-=node.mapped().asset->src.words.size()*4ull;
        for (auto& slot:node.mapped().slots)
            for (auto& variant:slot.variants) ReleaseDetailTicket(variant);
    }
}

bool TrimDetail()
{
    detail.evicted=detail.expired=0;
    if (detail.pages.empty() && detail.assets.empty()) return false;
    bool removed=false;
    auto completed=detail.batch.fence?detail.batch.fence->GetCompletedValue():0;
    // Only retire stale variants. The previous packet identified all
    // admitted targets and the bytes still needed for their missing pages.
    std::vector<std::pair<uint32_t,uint64_t>> stale;
    for (const auto& [id,page]:detail.pages)
    {
        const auto age=buildTick-page.requestedAt;
        if (page.availableAfter<=completed && (pressure || Protocol::Detail::PageSchedule::Stale(age,detail.reclaim!=0)))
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
        detail.aliases.erase(page.pageKey);
        detail.pages.erase(it);
        ++detail.evicted;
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
                for (auto& variant:slot.variants)
                    if (variant.pending && buildTick-variant.touched>Protocol::Detail::PageSchedule::HoldTicks)
                    {
                        ++detail.expired;
                        ReleaseDetailTicket(variant);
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
    detail.aliases.clear();
    detail.history.clear();
    detail.keys.clear();
    detail.control={};
    detail.feedbackFrame=0;
    detail.assets.clear();
    detail.expanded.clear();
    detail.roles.clear();
    detail.layout.clear();
    detail.previousLayout.clear();
    detail.stable.clear();
    detail.pendingStatic.clear();
    detail.selectedAt=detail.held=0;
    detail.sourceBytes=detail.bytes=detail.reclaim=0;
    detail.view={};
    detail.feedback={};
    detail.clock=0;
    detail.active=detail.waiting=detail.tickets=detail.coarseTickets=detail.deferred=0;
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
    using Schedule=D::PageSchedule;
    const bool backlog=detail.tickets>=64 || detail.deferred>0;
    detail.active=detail.waiting=detail.deferred=detail.original=detail.triangles=0;
    auto& distribution=detail.distribution;
    distribution={};
    for (auto& level:detail.levels) level=0;
    detail.keys.clear();
    if (!(buildTick%60u))
        std::erase_if(detail.history,[&](const auto& pair){return buildTick-pair.second.tick>60u;});
    detail.peak=0;
    detail.shifted=0;
    detail.reclaim=0;
    detail.hidden=false;
    detail.expanded.clear();
    detail.roles.clear();
    if (detail.control.fixed<0) { detail.control.scale=0; return; }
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
    detail.budget=budget;
    detail.control.Observe(budget ? float(detail.bytes)/float(budget) : 1.f,backlog);
    const float errorScale=detail.control.scale;
    const bool feedbackValid=detail.feedbackFrame && frame.FrameIndex-detail.feedbackFrame<=8u &&
        (frame.Flags&Protocol::ReflectionFlags::HistoryValid) && !(frame.Flags&Protocol::ReflectionFlags::ResetCache);
    // Behind-camera placements may have no raster feedback at all. Use the
    // same test during reuse and full selection, including after a turn.
    auto visibility=[&](const Protocol::Instance& item,const Bottom& b,unsigned i,uint64_t key,
                        float& radius,float& distance) {
        const D::V a{b.bounds[0][0],b.bounds[0][1],b.bounds[0][2]};
        const D::V z{b.bounds[1][0],b.bounds[1][1],b.bounds[1][2]};
        const auto p=D::World(item,(a+z)*0.5f);
        radius=D::Length(z-a)*0.5f*D::Scale(item);
        distance=detail.view.Distance(p,radius);
        if (D::Dot(p-detail.view.eye,direction)<-radius) return 2u;
        return feedbackValid && i>=shared->DynamicCount ? detail.feedback.Hidden(unsigned(key&16383u)) : 0u;
    };
    D::CoverBudget admission{budget,room};
    std::unordered_set<uint64_t> charged;
    std::map<unsigned,DetailCover> covers;
    // Keep an admitted cover for a short interval. Never extend its lifetime
    // through eviction, a cut, an asset replacement or a visibility change.
    bool hold=stable && detail.control.fixed==0 && detail.heldScale==errorScale && !detail.stable.empty() && detail.mode==frame.Fx.Debug &&
        !(frame.Flags&Protocol::ReflectionFlags::ResetCache) &&
        (pin || (previousPages>=64 && buildTick-detail.selectedAt<Schedule::HoldTicks)) && detail.bytes<=budget &&
        D::Length(detail.view.eye-detail.anchor)<0.40f &&
        D::Length(direction-detail.direction)<0.09f &&
        std::abs(detail.view.focal-detail.focal)<0.015f*detail.focal;
    if (hold)
    {
        for (const auto& [relative,cover]:detail.stable)
        {
            const unsigned i=shared->DynamicCount+relative;
            if (i>=total) { hold=false; break; }
            const auto& item=shared->Instances[i];
            if (item.Id!=cover.parent || !DetailCandidate(item) || !bottoms.contains(item.Id) ||
                std::memcmp(cover.transform,item.Transform,sizeof(cover.transform)))
            { hold=false; break; }
            float radius=0,distance=0;
            const auto& base=bottoms.at(item.Id);
            const auto hidden=visibility(item,base,i,D::Placement(item),radius,distance);
            if (!pin && cover.hidden && !hidden) { hold=false; break; }
            uint64_t bytes=0;
            for (auto id:cover.ids)
            {
                auto p=detail.pages.find(id);
                if (p==detail.pages.end() || p->second.availableAfter>completed) { hold=false; break; }
                const auto& page=p->second;
                if (!pin && page.detailLevel>=3)
                {
                    const float projection=detail.view.focal/(0.25f+distance);
                    const unsigned priority=feedbackValid ? (std::max)(
                        detail.feedback.Priority(base.triangleOffset,hidden!=0),
                        detail.feedback.Priority(page.triangleOffset,hidden!=0)) : 0u;
                    if (!(distance>4.f && distance<120.f) ||
                        (item.Flags&(Protocol::InstanceFlags::DynamicRigid|Protocol::InstanceFlags::Clearcoat)) ||
                        detail.control.Coarse(2.f*radius*projection,hidden,priority)<page.detailLevel ||
                        page.deviation*D::Scale(item)*projection>(hidden?4.f:0.65f)*errorScale)
                    { hold=false; break; }
                }
                if (charged.insert(page.pageKey).second) bytes+=page.bytes;
            }
            if (!hold || !admission.Reserve(bytes,cover.ids.size()-size_t(cover.displaced))) { hold=false; break; }
            covers.emplace(i,cover);
        }
    }
    if (!hold)
    {
        covers.clear();
        charged.clear();
        detail.heldScale=errorScale;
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
            // Only the resident cover is pinned, not unrelated pending levels.
            if (a!=detail.assets.end()) a->second.seen=buildTick;
            auto& history=detail.history[D::Placement(shared->Instances[i])];
            history.tick=buildTick;
            for (auto id:cover.ids) detail.pages.at(id).requestedAt=buildTick;
        }
    }
    struct Candidate
    {
        float rank;
        unsigned index,feedback,coarse,hidden;
        uint64_t placement;
        float projection;
    };
    distribution.heldScan=unsigned(hold);
    std::vector<Candidate> candidates,reductions;
    size_t pendingIndex=0;
    for (unsigned i=0;i<total;++i)
    {
        const auto& item=shared->Instances[i];
        if (!item.CameraVisible() && !item.ResidencyOnly()) detail.hidden=true;
        const bool retry=hold && i>=shared->DynamicCount;
        if (retry)
        {
            if (pendingIndex==detail.pendingStatic.size() ||
                detail.pendingStatic[pendingIndex]!=i-shared->DynamicCount) continue;
            ++pendingIndex;
            if (pin || covers.contains(i)) continue;
        }
        if (!DetailCandidate(item)) continue;
        auto found=bottoms.find(item.Id);
        if (found==bottoms.end()) continue;
        const auto& b=found->second;
        if (b.flatDetail || !b.rasterOffset || b.dynamic || b.cutout || b.emissive || b.storefront ||
            b.indices>3*D::FacesPerPage*D::MaxPages || b.vertices>65536) continue;
        float radius,d;
        const auto key=D::Placement(item);
        const unsigned hidden=visibility(item,b,i,key,radius,d);
        if (!(d<120.f)) continue;
        if (hidden==1) ++distribution.occluded;
        if (hidden==2) ++distribution.outside;
        unsigned priority=feedbackValid?detail.feedback.Priority(b.triangleOffset,hidden!=0):0u;
        bool recent=false;
        bool retained=false;
        if (auto old=detail.history.find(key);old!=detail.history.end())
        {
            recent=buildTick-old->second.tick<=1u;
            if (recent && feedbackValid)
                for (auto id:old->second.ids)
                    if (auto page=detail.pages.find(id);page!=detail.pages.end())
                        priority=(std::max)(priority,detail.feedback.Priority(page->second.triangleOffset,hidden!=0));
            retained=feedbackValid && old->second.foreground && buildTick-old->second.foreground<=4u;
        }
        // Never displace skinned, coated or close objects with a proxy. A
        // hidden placement still participates in all secondary ray types.
        const float projection=detail.view.focal/(0.25f+d);
        const bool eligible=i>=shared->DynamicCount && d>4.f && b.indices>=96 &&
            !(item.Flags&(Protocol::InstanceFlags::DynamicRigid|Protocol::InstanceFlags::Clearcoat));
        auto coarse=eligible && !retained?detail.control.Coarse(2.f*radius*projection,hidden,priority):0u;
        if (retry && !coarse) continue;
        if (coarse)
        {
            // Permanently failed reductions must not monopolize the shortlist.
            auto asset=detail.assets.find(item.Id);
            if (asset!=detail.assets.end() && !asset->second.slots.empty())
            {
                const auto& variants=asset->second.slots.back().variants;
                const float allowed=(hidden?4.f:0.65f)*errorScale;
                const float scale=D::Scale(item)*projection;
                while (coarse>=3)
                {
                    const auto& variant=variants[coarse-3];
                    if (!variant.failed && variant.deviation*scale<=allowed) break;
                    if (!variant.failed) ++distribution.deviation;
                    --coarse;
                }
                if (coarse<3) { ++distribution.exhausted; continue; }
            }
        }
        if (!coarse && (d>=36.f || (hidden && priority<3 && !retained))) continue;
        const float sizePenalty=(std::min)(3.f,float(b.indices)/(3.f*D::FacesPerPage*16.f));
        const float rank=coarse ? 8.f+0.12f*d-2.f*sizePenalty :
            d+sizePenalty-2.f*float(priority);
        auto& lane=coarse?reductions:candidates;
        lane.push_back({rank-(recent?0.75f:0.f),i,priority,coarse,hidden,key,projection});
    }
    detail.pendingStatic.clear();
    distribution.coarseCandidates=unsigned(reductions.size());
    distribution.candidates=unsigned(candidates.size()+reductions.size());
    auto shortlist=[](auto& lane,size_t limit) {
        const auto n=(std::min)(lane.size(),limit);
        std::partial_sort(lane.begin(),lane.begin()+n,lane.end(),[](const auto& a,const auto& b){
            return a.rank!=b.rank ? a.rank<b.rank : a.index<b.index;
        });
        lane.resize(n);
    };
    shortlist(reductions,Schedule::CoarseLimit);
    distribution.coarseRanked=unsigned(reductions.size());
    shortlist(candidates,Schedule::RankLimit-reductions.size());
    candidates.insert(candidates.begin(),reductions.begin(),reductions.end());
    const auto count=candidates.size();
    distribution.ranked=unsigned(count);
    auto& requests=distribution.requests;
    auto& builds=distribution.builds;
    unsigned layouts=0;
    uint64_t missing=0,blocked=0;
    for (size_t j=0;j<count;++j)
    {
        const auto& candidate=candidates[j];
        const auto i=candidate.index,priority=candidate.feedback;
        const auto coarse=candidate.coarse;
        if (coarse) detail.pendingStatic.push_back(i-shared->DynamicCount);
        const auto& instance=shared->Instances[i];
        auto found=detail.assets.find(instance.Id);
        if (found==detail.assets.end())
        {
            if (!Schedule::CanLayout(coarse!=0,layouts)) { ++distribution.layoutLimit; continue; }
            if (detail.sourceBytes>=48ull<<20 || detail.assets.size()>=768) { ++distribution.sourceLimit; continue; }
            auto asset=std::make_shared<D::Asset>();
            if (!DetailSource(bottoms.at(instance.Id),instance,asset->src)) { ++distribution.sourceFailed; continue; }
            if (!detail.stream->Request(asset,{},0,0,i>=shared->DynamicCount?cell:0,coarse!=0))
            { ++distribution.workerLimit; continue; }
            ++layouts;
            detail.sourceBytes+=asset->src.words.size()*4ull;
            found=detail.assets.emplace(instance.Id,DetailAsset{asset,{},buildTick}).first;
        }
        auto& entry=found->second;
        entry.seen=buildTick;
        auto& asset=entry.asset;
        if (!asset->ready.load(std::memory_order_acquire)) { ++detail.waiting; ++distribution.layoutWait; continue; }
        if (asset->bounds.empty()) { ++distribution.sourceFailed; continue; }
        const unsigned parts=unsigned(asset->bounds.size());
        if (!coarse && !asset->canRefine) continue;
        if (entry.slots.empty()) entry.slots.resize(parts+1);
        auto& history=detail.history[candidate.placement];
        if (history.source!=asset->key || (history.tick && buildTick-history.tick>Schedule::HoldTicks))
        {
            history={};
            history.source=asset->key;
        }
        history.tick=buildTick;
        if (priority==3 && !candidate.hidden) history.foreground=buildTick;
        std::vector<unsigned> levels;
        const bool hybridStatic=frame.Fx.Debug==21u && i>=shared->DynamicCount && priority<3 &&
            !(instance.Flags&(Protocol::InstanceFlags::DynamicRigid|Protocol::InstanceFlags::Clearcoat));
        if (coarse)
        {
            unsigned level=coarse;
            while (level>=3 && entry.slots.back().variants[level-3].failed) --level;
            if (level<3) { ++distribution.rejected; continue; }
            levels.push_back(level);
        }
        else
        {
            bool refine=false;
            for (unsigned p=0;p<parts;++p)
            {
                auto& slot=entry.slots[p];
                const auto& bounds=asset->bounds[p];
                unsigned prior=history.levels.size()==parts && history.levels[p]<3?history.levels[p]:0;
                unsigned level=detail.view.Level(instance,bounds,priority,prior,hybridStatic,slot.peak,
                    &distribution.reduced,errorScale);
                if (level==1 && !bounds.bands) level=0;
                while (level && slot.variants[level].failed) --level;
                if (slot.variants[level].failed) { refine=false; break; }
                levels.push_back(level);
                refine|=level!=0;
            }
            if (!refine) continue;
        }
        // Charge only new content. The same source can have several live
        // covers, each selected independently of the other placements.
        auto variantAt=[&](unsigned p)->DetailVariant& {
            return entry.slots[coarse?parts:p].variants[levels[p]%3u];
        };
        uint64_t charge=0;
        for (unsigned p=0;p<levels.size();++p)
        {
            auto& variant=variantAt(p);
            auto key=D::PageKey(asset->key,p,levels[p]);
            if (auto alias=detail.aliases.find(key);alias!=detail.aliases.end())
            {
                variant.id=alias->second;
                variant.cost=uint32_t(detail.pages.at(variant.id).bytes);
            }
            if (!charged.contains(key)) charge+=variant.Estimate(levels[p]);
        }
        if (!admission.Reserve(charge,coarse?0u:levels.size())) { ++detail.deferred; ++distribution.admissionLimit; continue; }
        std::vector<uint64_t> cover;
        bool displaced=coarse!=0;
        for (unsigned p=0;p<levels.size();++p)
        {
            const unsigned want=levels[p];
            const auto key=D::PageKey(asset->key,p,want);
            const bool first=charged.insert(key).second;
            auto& variant=variantAt(p);
            variant.touched=buildTick;
            const bool ready=first && variant.pending && variant.pending->ready.load(std::memory_order_acquire) &&
                !detail.pages.contains(variant.id);
            const bool canBuild=Schedule::CanBuild(coarse!=0,builds);
            const bool fits=!variant.cost || detail.bytes+variant.cost<=budget;
            if (ready && !fits) ++distribution.memoryLimit;
            else if (ready && !canBuild) ++distribution.buildLimit;
            if (ready && fits && canBuild)
            {
                auto& page=variant.pending->page;
                if (!page.mesh.Vertices)
                {
                    variant.failed=true;
                    ++distribution.failedPage;
                    ReleaseDetailTicket(variant);
                }
                else if (detail.batch.Begin(device.Get()))
                {
                    uint32_t bytes=0;
                    auto& id=variant.id;
                    if (!id) id=~++detail.nextId;
                    page.mesh.Id=id;
                    MeshUpload upload{page.mesh,reinterpret_cast<const uint8_t*>(page.words.data())};
                    bool built=false;
                    try { built=BuildBottom(upload,bytes,true); }
                    catch (const std::runtime_error&)
                    {
                        detail.disabled=true;
                        detail.batch.Submit();
                        detail.active=0;
                        return;
                    }
                    if (bytes!=UINT32_MAX && bytes) variant.cost=bytes;
                    if (built)
                    {
                        auto& gpu=detail.pages.at(id);
                        gpu.pageKey=key;
                        detail.aliases[key]=id;
                        gpu.detailLevel=want;
                        gpu.deviation=page.deviation;
                        if (want==2) entry.slots[p].peak=page.deviation;
                        added.push_back(&gpu);
                    }
                    else if (!bytes || bytes==UINT32_MAX)
                    {
                        variant.failed=true;
                        ++distribution.failedPage;
                    }
                    else ++distribution.memoryLimit;
                    // Keep the CPU page on a temporary budget failure. Re-reading
                    // the same disk entry does not make its BLAS any smaller.
                    if (built || variant.failed) ReleaseDetailTicket(variant);
                    ++builds;
                    if (coarse) ++distribution.coarseBuilds;
                }
                else ++distribution.fenceWait;
            }
            auto gpu=detail.pages.find(variant.id);
            if (gpu!=detail.pages.end())
            {
                gpu->second.requestedAt=buildTick;
                variant.deviation=gpu->second.deviation;
                ReleaseDetailTicket(variant);
            }
            if (gpu==detail.pages.end() || gpu->second.availableAfter>completed)
            {
                const bool absent=gpu==detail.pages.end();
                if (!first) continue;
                ++detail.waiting;
                if (!absent) { ++distribution.fenceWait; continue; }
                if (variant.failed) continue;
                const auto estimate=variant.Estimate(want);
                if (variant.pending) { missing+=estimate; continue; }
                if (!Schedule::CanRequest(coarse!=0,requests)) { ++distribution.requestLimit; continue; }
                if (!Schedule::TicketRoom(coarse!=0,detail.tickets,detail.coarseTickets))
                { ++distribution.ticketLimit; continue; }
                if (detail.bytes+estimate>budget)
                {
                    ++distribution.memoryLimit;
                    blocked=(std::max)(blocked,estimate);
                    continue;
                }
                auto ticket=std::make_shared<D::Ticket>();
                if (!detail.stream->Request(asset,ticket,p,want,i>=shared->DynamicCount?cell:0))
                { ++distribution.workerLimit; continue; }
                ++detail.tickets;
                if (coarse) { ++detail.coarseTickets; ++distribution.coarseRequests; }
                variant.pending=std::move(ticket);
                missing+=estimate;
                ++requests;
                continue;
            }
            if (coarse && gpu->second.deviation*D::Scale(instance)*candidate.projection >
                (candidate.hidden?4.f:0.65f)*errorScale)
            {
                ++distribution.rejected;
                ++distribution.deviation;
                continue;
            }
            if (!first) ++distribution.shared;
            else ++distribution.cached;
            displaced|=want==2 && gpu->second.deviation>0.f;
            cover.push_back(variant.id);
        }
        if (cover.size()!=levels.size())
        {
            ++distribution.fallbacks;
            // Keep a complete fine cover while its replacement is pending.
            // Never reuse a hidden proxy after a visibility change.
            if (coarse || history.ids.size()!=parts || history.levels.size()!=parts ||
                history.levels.front()>=3) continue;
            bool available=true;
            displaced=false;
            for (auto oldId:history.ids)
            {
                auto old=detail.pages.find(oldId);
                if (old==detail.pages.end() || old->second.availableAfter>completed)
                { available=false; break; }
                displaced|=old->second.detailLevel==2 && old->second.deviation>0.f;
            }
            if (!available) continue;
            cover=history.ids;
            levels=history.levels;
        }
        {
            history.ids=cover;
            history.levels=levels;
            DetailCover selection{std::move(cover),displaced,instance.Id,priority,{},candidate.hidden};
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
    std::sort(detail.pendingStatic.begin(),detail.pendingStatic.end());
    // Reclaim for actual outstanding requests and at most one blocked page.
    // The full wish list may include hundreds of never-queued variants.
    const auto needed=detail.bytes+missing+blocked;
    if (needed>budget) detail.reclaim=needed-budget;
    detail.batch.Submit();
    if (!detail.active) return;
    detail.expanded.reserve(total+detail.active);
    detail.keys.reserve(total+detail.active);
    detail.roles.reserve(total+detail.active);
    auto next=covers.begin();
    for (unsigned i=0;i<total;++i)
    {
        const auto& original=shared->Instances[i];
        const auto key=D::Placement(original);
        const bool covered=next!=covers.end() && next->first==i;
        // A ray starting on a displaced surface could immediately hit its
        // old parent. Share its cover with shadow and indirect rays. Normal
        // bands alone are coplanar and can keep the cheap world parent.
        if (!covered || !next->second.displaced)
        {
            detail.keys.push_back(key);
            detail.expanded.push_back(original);
            detail.roles.push_back(0);
            if (!covered) continue;
            detail.expanded.back().SetCameraVisible(false);
            detail.roles.back()=3; // unchanged ray parent behind camera-only pages
        }
        else if (i<shared->DynamicCount) --detail.dynamic;
        for (auto id:next->second.ids)
        {
            detail.keys.push_back(key);
            auto& patch=detail.expanded.emplace_back(original);
            patch.Id=id;
            detail.roles.push_back(next->second.displaced?2:1);
            detail.layout.emplace_back(i,id);
            if (i<shared->DynamicCount) ++detail.dynamic;
        }
        ++next;
    }
}
