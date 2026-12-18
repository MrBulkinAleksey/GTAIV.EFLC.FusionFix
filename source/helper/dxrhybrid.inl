// Private members of Pass. The atlas and indirect scratch remain on the
// direct queue. No host depth, light matrices or shadow resources are used.
static constexpr UINT SunSize = 1536;
static_assert(2*SunSize == LampShadowCache::Width);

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
    d.Width = LampShadowCache::Width;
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

HybridInfo PrepareHybrid(const DxrScene::Scene& scene, const Constants& cb, bool active, bool cameraRays, bool useMaps, LogFunction log)
{
    HybridInfo info{};
    auto& r = raster;
    auto& m = r.shadows;
    const UINT disabled = scene.RasterDisabled();
    // Interactive PT shares lamp visibility. Only Hybrid enables the sun
    // cascades and material GI. Reference frames always use ray visibility.
    if (cameraRays && indirect && r.waterArgs && r.waterJobs &&
        !(disabled & Protocol::RasterDisable::HybridFilm)) info.features |= HybridInfo::Film;
    if (active && !(disabled & Protocol::RasterDisable::HybridGI)) info.features |= HybridInfo::GI;
    if (!useMaps || !(cb.giMode & 65536u) || !r.count || m.failed || (disabled & Protocol::RasterDisable::HybridMaps))
    {
        m.lamps = {};
        return info;
    }
    if (!m.atlas)
    {
        try
        {
            CreateHybridMaps();
            log("DX12 shadow atlas ready, two %u sun cascades, %u static lamps and %u overlays",
                SunSize,LampShadowCache::Static,LampShadowCache::Dynamic);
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
    const bool bounded = cb.lightCount && scene.LampCasters(m.casters);
    std::array<float,Protocol::MaxLights> demand{};
    for (UINT i=0;i<cb.lightCount;++i)
    {
        const auto& light=cb.lights[i];
        if (!r.receivers.Reaches(light.Position,1.f/light.InverseRadius+std::abs(light.HalfSpacing))) continue;
        demand[i]=(disabled & Protocol::RasterDisable::LampFeedback) ? 1.f :
            r.demand.Weight(light,cb.frame,scene.Frame()->SceneEpoch);
    }
    m.lamps.Prepare(info,{cb.lights,cb.lightCount},cb.eyePosition,cb.gridOrigin,
        r.geometryKeys,bounded ? nullptr : r.movingKeys,cb.frame,scene.Frame()->SceneEpoch,m.casters,demand);
    return info;
}

void DrawHybridMaps(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene, UINT64 camera,
    const Constants& cb, const HybridInfo& info)
{
    auto& r = raster;
    auto& m = r.shadows;
    const bool drawSun=cb.parity==21u && cb.sunIntensity>0.f;
    if (!drawSun && !info.refresh) return;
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
    for (UINT tile=0;tile<14;++tile)
    {
        const bool sun = tile < 2;
        const UINT lamp = sun ? 0u : (tile-2)/6;
        if (sun ? !drawSun : !(info.refresh & (1u<<lamp))) continue;
        const auto job=m.lamps.jobs[lamp];
        const UINT face=sun ? 0 : (tile-2)%6;
        if (!sun && !(job.faces & (1u<<face))) continue;
        if (timeLamps && !sun && !(job.faces & ((1u<<face)-1u)))
            cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+lamp*2);
        const auto rectAt=LampShadowCache::Address(job.slot,face);
        const UINT size=sun ? SunSize : rectAt.size;
        const UINT x=sun ? tile*SunSize : rectAt.x, y=sun ? 0u : rectAt.y;
        const D3D12_RECT rect{LONG(x),LONG(y),LONG(x+size),LONG(y+size)};
        const D3D12_VIEWPORT viewport{float(x),float(y),float(size),float(size),0,1};
        const float clear[4]{1,0,0,0};
        cmd->ClearRenderTargetView(color,clear,1,&rect);
        cmd->ClearDepthStencilView(depth,D3D12_CLEAR_FLAG_DEPTH,1,0,1,&rect);
        cmd->RSSetViewports(1,&viewport);
        cmd->RSSetScissorRects(1,&rect);
        UINT view[5]{sun ? tile : 2u+job.slot*6u+face};
        if (!sun)
        {
            const auto& light = cb.lights[info.lights[lamp]-1];
            std::memcpy(view+1,light.Position,3*sizeof(float));
            view[4] = std::bit_cast<UINT>(light.InverseRadius);
        }
        cmd->SetComputeRoot32BitConstants(9,5,view,0);
        cmd->SetGraphicsRoot32BitConstants(9,5,view,0);
        // DrawVisibility resets the full header before the camera pass.
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,false);
        cmd->CopyBufferRegion(args,0,r.upload.Get(),offset,4);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,true);
        cmd->SetPipelineState(m.cull.Get());
        cmd->Dispatch((r.count+63)/64,1,1);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
        cmd->SetPipelineState(m.draw.Get());
        cmd->ExecuteIndirect(r.draws.Get(),r.count,args,64,args,0);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
        if (!sun && !(job.faces>>(face+1)))
        {
            if (timeLamps)
            {
                cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+lamp*2+1);
                cmd->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,query+lamp*2,2,r.readback.Get(),
                    RasterReadbackStride*slot+LampReadback+lamp*16u);
            }
            m.lamps.Complete(lamp);
        }
    }
    cmd->OMSetRenderTargets(0,nullptr,FALSE,nullptr);
    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
    cmd->ResourceBarrier(1,&b);
}
