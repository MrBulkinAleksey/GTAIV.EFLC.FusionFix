// Private members of Pass. The atlas and indirect scratch remain on the
// direct queue. No host depth, light matrices or shadow resources are used.
static_assert(SunCache::Count==5);

void CreateHybridMaps()
{
    auto& m = raster.shadows;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = raster.root.Get();
    cs.CS = {DxrCullCastersShader,sizeof(DxrCullCastersShader)};
    Check(device->CreateComputePipelineState(&cs,IID_PPV_ARGS(&m.cull)),"caster culling");
    auto p = RasterGraphics();
    p.VS = {DxrCasterVSShader,sizeof(DxrCasterVSShader)};
    p.PS = {DxrCasterPSShader,sizeof(DxrCasterPSShader)};
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    p.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
    Check(device->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&m.draw)),"shadow rasterization");

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.NumDescriptors = 1;
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&m.rtv)),"shadow RTV");
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    Check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&m.dsv)),"shadow DSV");
    D3D12_HEAP_PROPERTIES memory{};
    memory.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = SunCache::Width;
    d.Height = LampShadowCache::Height;
    d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Format = p.RTVFormats[0];
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    Check(device->CreateCommittedResource(&memory,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        nullptr,IID_PPV_ARGS(&m.atlas)),"shadow atlas");
    d.Format = p.DSVFormat;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    Check(device->CreateCommittedResource(&memory,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_DEPTH_WRITE,
        nullptr,IID_PPV_ARGS(&m.depth)),"shadow depth");
    device->CreateRenderTargetView(m.atlas.Get(),nullptr,m.rtv->GetCPUDescriptorHandleForHeapStart());
    device->CreateDepthStencilView(m.depth.Get(),nullptr,m.dsv->GetCPUDescriptorHandleForHeapStart());
}

HybridInfo PrepareHybrid(const DxrScene::Scene& scene, const Constants& cb, bool active, bool cameraRays, bool useMaps, UINT level, LogFunction log)
{
    HybridInfo info{};
    auto& r = raster;
    auto& m = r.shadows;
    const UINT disabled = scene.RasterDisabled();
    // Interactive PT uses sun maps only for secondary diffuse lighting.
    // Reference frames always use ray visibility.
    if (cameraRays && indirect && r.waterArgs && r.waterJobs && !r.filmScratchFailed &&
        !(scene.Frame()->Sampling & Protocol::CameraSampling::Reference) &&
        !(disabled & Protocol::RasterDisable::HybridFilm)) info.features |= HybridInfo::Film;
    if (active && !(disabled & Protocol::RasterDisable::HybridGI)) info.features |= HybridInfo::GI;
    if (!useMaps || !(cb.giMode & RasterPrimary) || !r.count || m.failed || (disabled & Protocol::RasterDisable::HybridMaps))
    {
        m.lamps = {};
        m.sun = {};
        return info;
    }
    if (!m.atlas)
    {
        try
        {
            CreateHybridMaps();
            log("DX12 shadow atlas ready, %u sun cascades, %u static lamps and %u overlays",
                SunCache::Count,LampShadowCache::Static,LampShadowCache::Dynamic);
        }
        catch (const std::exception& e)
        {
            m = {};
            m.failed = true;
            log("DX12 Hybrid shadow maps unavailable, retaining DXR visibility: %s",e.what());
            return info;
        }
    }
    info.features |= HybridInfo::Maps;
    const float sunLength=std::sqrt(SunCache::Dot(cb.sunDirection,cb.sunDirection));
    // Camera PT already traces primary sunlight. Trade cascade rebuilds
    // for additional diffuse visibility queries under sustained load.
    const bool allCascades = (scene.Frame()->Sampling & Protocol::CameraSampling::AllCascades)!=0;
    const unsigned levels = allCascades || level<3 ? SunCache::Count :
        active ? (level<6 ? 3u : 2u) : (level<5 ? 2u : 0u);
    if (levels && (active || cb.parity==22u) && cb.sunIntensity>0.f && sunLength>1.e-5f && std::isfinite(sunLength))
    {
        uint32_t keys[SunCache::Count]{};
        float axis[3]{};
        for (unsigned k=0;k<3;++k) axis[k]=cb.sunDirection[k]/sunLength;
        scene.SunKeys(cb.eyePosition,axis,(scene.Frame()->Sampling & Protocol::CameraSampling::LegacySunKeys)!=0,keys);
        m.sun.Prepare(cb.eyePosition,axis,scene.Frame()->SceneEpoch,cb.frame,keys,
            (cb.flags&Protocol::ReflectionFlags::ResetCache)!=0,cb.parity,
            !allCascades,levels);
    }
    else m.sun={};
    const bool bounded = cb.lightCount && scene.LampCasters(m.casters);
    std::array<float,Protocol::MaxLights> demand{};
    for (UINT i=0;i<cb.lightCount;++i)
    {
        const auto& light=cb.lights[i];
        if (!r.receivers.Reaches(light.Position,1.f/light.InverseRadius+std::abs(light.HalfSpacing))) continue;
        demand[i]=((disabled & Protocol::RasterDisable::LampFeedback) || r.demand.mode!=cb.parity) ? 1.f :
            r.demand.Weight(light,cb.frame,scene.Frame()->SceneEpoch,level);
    }
    m.lamps.Prepare(info,{cb.lights,cb.lightCount},cb.eyePosition,cb.gridOrigin,
        r.geometryKeys,bounded ? nullptr : r.movingKeys,cb.frame,scene.Frame()->SceneEpoch,m.casters,demand,level);
    return info;
}

void DrawHybridMaps(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene, UINT64 camera,
    const Constants& cb, const HybridInfo& info)
{
    auto& r = raster;
    auto& m = r.shadows;
    if (!m.sun.mask && !info.refresh) return;
    const UINT64 offset = slot*PacketStride;
    auto* args = r.args.Get();
    const auto color = m.rtv->GetCPUDescriptorHandleForHeapStart();
    const auto depth = m.dsv->GetCPUDescriptorHandleForHeapStart();
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = m.atlas.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cmd->ResourceBarrier(1,&b);
    cmd->SetComputeRootSignature(r.root.Get());
    cmd->SetComputeRootConstantBufferView(0,camera);
    cmd->SetComputeRootShaderResourceView(1,scene.InstanceMetaBuffer()->GetGPUVirtualAddress());
    cmd->SetComputeRoot32BitConstant(4,r.count,0);
    cmd->SetComputeRootShaderResourceView(5,r.upload->GetGPUVirtualAddress()+offset+PacketHeader);
    cmd->SetComputeRootUnorderedAccessView(6,args->GetGPUVirtualAddress());
    cmd->SetGraphicsRootSignature(r.root.Get());
    cmd->SetGraphicsRootConstantBufferView(0,camera);
    cmd->SetGraphicsRootShaderResourceView(1,scene.InstanceMetaBuffer()->GetGPUVirtualAddress());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->OMSetRenderTargets(1,&color,FALSE,&depth);
    const bool timeLamps=queryHeap && (info.features & HybridInfo::Census);
    const UINT query=(RasterTicks+ComputeTicks)*FrameSlots+LampTicks*slot;
    constexpr UINT solar=2*SunCache::Count;
    for (UINT tile=0;tile<solar+12;++tile)
    {
        const bool sun=tile<solar;
        const UINT lamp=sun?0:(tile-solar)/6;
        if (sun ? !(m.sun.mask&(1u<<tile)) : !(info.refresh&(1u<<lamp))) continue;
        const auto job=m.lamps.jobs[lamp];
        const UINT face=sun?0:(tile-solar)%6;
        if (!sun && !(job.faces & (1u<<face))) continue;
        const UINT metric=sun?tile+2:lamp;
        if (timeLamps && (sun || !(job.faces & ((1u<<face)-1u))))
            cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+metric*2);
        UINT view[20]{};
        SunCache::Rect rectAt{};
        SunCache::Update lampUpdate{};
        if (sun)
        {
            rectAt=SunCache::Address(tile);
            view[0]=512u+tile;
            std::memcpy(view+8,&m.sun.projection[tile%SunCache::Count],12*sizeof(UINT));
        }
        else
        {
            const auto a=LampShadowCache::Address(job.slot,face);
            rectAt={a.x,a.y,a.size};
            lampUpdate.Add(0,0,int(a.size),int(a.size),int(a.size),0,0);
            view[0]=2u+job.slot*6u+face;
            const auto& light=cb.lights[info.lights[lamp]-1];
            std::memcpy(view+1,light.Position,3*sizeof(float));
            view[4]=std::bit_cast<UINT>(light.InverseRadius);
        }
        cmd->SetComputeRoot32BitConstants(9,20,view,0);
        cmd->SetGraphicsRoot32BitConstants(9,20,view,0);
        // DrawVisibility resets the full header before the camera pass.
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,false);
        cmd->CopyBufferRegion(args,0,r.upload.Get(),offset,4);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,true);
        cmd->SetPipelineState(m.cull.Get());
        cmd->Dispatch((r.count+63)/64,1,1);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
        cmd->SetPipelineState(m.draw.Get());
        const auto& update=sun?m.sun.updates[tile]:lampUpdate;
        for (unsigned j=0;j<update.count;++j)
        {
            const auto& region=update.regions[j];
            const LONG x=LONG(rectAt.x),y=LONG(rectAt.y);
            const D3D12_RECT rect{x+region.left,y+region.top,x+region.right,y+region.bottom};
            const D3D12_VIEWPORT viewport{float(x+region.dx),float(y+region.dy),float(rectAt.size),float(rectAt.size),0,1};
            const float clear[4]{1,0,0,0};
            cmd->ClearRenderTargetView(color,clear,1,&rect);
            cmd->ClearDepthStencilView(depth,D3D12_CLEAR_FLAG_DEPTH,1,0,1,&rect);
            cmd->RSSetViewports(1,&viewport);
            cmd->RSSetScissorRects(1,&rect);
            cmd->ExecuteIndirect(r.draws.Get(),r.count,args,64,args,0);
        }
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
        if (sun || !(job.faces>>(face+1)))
        {
            if (timeLamps)
            {
                cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+metric*2+1);
                cmd->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+metric*2,2,r.readback.Get(),
                    RasterReadbackStride*slot+LampReadback+metric*16u);
            }
            if (!sun) m.lamps.Complete(lamp);
        }
    }
    cmd->OMSetRenderTargets(0,nullptr,FALSE,nullptr);
    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
    cmd->ResourceBarrier(1,&b);
}
