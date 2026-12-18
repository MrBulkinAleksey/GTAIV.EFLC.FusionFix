// Private members of Pass. Draw packet uploads and telemetry follow the
// direct queue's fenced frame slots. Visibility and history stay on that queue.
static constexpr UINT RasterSurfaceStride = 10u * sizeof(uint32_t);
static constexpr UINT RasterCountsOffset = 64u + (RasterTicks+ComputeTicks) * sizeof(uint64_t);
static constexpr UINT FeedbackOffset = 64 + 80*Protocol::MaxInstances;
static_assert(FeedbackOffset/4==655376); // GeometryHeader in dxrreflections.hlsl
static constexpr UINT FeedbackSize = sizeof(Protocol::Detail::Feedback);
static constexpr UINT FeedbackReadback = RasterCountsOffset + 32u;
static constexpr UINT RasterReadbackStride = FeedbackReadback + FeedbackSize;
struct RasterState
{
    std::vector<DxrScene::Scene::RasterPacket> uploadedPackets[FrameSlots];
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12CommandSignature> draws;
    ComPtr<ID3D12PipelineState> cull, graphics, farGraphics, unpack, shade, bounce, accumulate, film, composite, filter, filterWide, filterFinal;
    ComPtr<ID3D12Resource> farTarget, farDepth;
    ComPtr<ID3D12DescriptorHeap> farRtv, farDsv;
    bool farFailed = false;
    ComPtr<ID3D12PipelineState> prepareNrd, resolveNrd, resolveRawNrd;
    bool nrdPipeFailed = false, nrdReady = false;
    ComPtr<ID3D12PipelineState> postFxExtract, postFxCombine;
    bool postFxFailed = false;
    ComPtr<ID3D12PipelineState> cloudVolume, skyCloudLut, renderClouds;
    ComPtr<ID3D12Resource> cloudBaseVol, cloudDetailVol, skyCloudLutTex, skyTransmittanceLut, cloudsHistory[2];
    bool cloudVolumeBuilt = false, skyCloudLutSrv = false, cloudsFailed = false;
    ComPtr<ID3D12Resource> deviceDepth, motion, levels, guide, oldGuide;
    ComPtr<ID3D12Resource> diffuseAlbedo, specularAlbedo, normalRoughness;
    bool exportGuides = false;
    ComPtr<ID3D12Resource> worldCache, endpoints, dispatchArgs[3];
    ComPtr<ID3D12PipelineState> shadeWater;
    ComPtr<ID3D12Resource> waterJobs, waterArgs;
    struct ShadowMaps
    {
        ComPtr<ID3D12Resource> atlas, depth;
        ComPtr<ID3D12DescriptorHeap> rtv, dsv;
        ComPtr<ID3D12PipelineState> cull, draw;
        LampShadowCache lamps;
        bool failed = false;
    } shadows;
    ComPtr<ID3D12PipelineState> classifyBounce, glossyBounce;
    ComPtr<ID3D12PipelineState> waveGlossy, waveSecond, waveThird, binBillboards;
    struct DiffuseVariant
    {
        ComPtr<ID3D12PipelineState> first, wave;
        bool compactReady = false, waveReady = false;
    } diffuse[2];
    bool fastDiffuse = false, fastDiffuseFailed = false;
    ComPtr<ID3D12Resource> pathStates, continuations, directHistory[2], billboardMasks;
    bool waveFailed = false, binFailed = false, directFailed = false;
    uint32_t cloudEpoch = 0;
    uint32_t geometryKeys[256]{}, movingKeys[256]{}, lightKeys[256]{};
    UINT geometryChanges = 0, motionChanges = 0, lightChanges = 0, resets = 0;
    float cloudEye[3]{};
    bool compactFailed = false;
    bool useCompact = false, useWave = false;
    bool worldFailed = false;
    ComPtr<ID3D12PipelineState> hierarchy;
    ComPtr<ID3D12Resource> visibility, depth, gbuffer, args, upload, readback, history[2], specHistory[2], filterScratch, moments[2];
    ComPtr<ID3D12DescriptorHeap> rtv, dsv;
    bool failed = false, visibilityFailed = false, filterFailed = false, canReduce = false, pending[FrameSlots]{};
    UINT count = 0, billboardCount = 0, lastMode = 0, lastGiMode = 0, lastFrame = 0, lastWidth = 0, lastHeight = 0;
    UINT reports = 0, lastDisabled = 0, reportMode = 0;
    bool reportReduced = false;
    struct Sample
    {
        UINT width, height, options, perf, frame, epoch;
        float budget;
        bool cameraRays;
        UINT giMode;
        double computeTicksPerMs;
        bool hemisphere;
        UINT hybrid, lampMaps, refreshed;
    } samples[FrameSlots]{};
    struct SecondaryTotals
    {
        uint64_t held, traced, rays, terminals, cached, queued, worldHits, worldFrames, cloudFrames, nrdFrames, compactFrames;
        uint64_t waveFrames, second, third, directFrames, lutFrames, waterJobs, coveredFrames, submergedFrames;
        uint64_t filmRays, filmFallback, filmCamera, filmEnvironment, hemisphereFrames;
        UINT mapFrames, filmQueueFrames, giFrames, lampMaps, refreshed;
    } secondary{};
    double elapsed[RasterTicks-1]{}, budgetSum = 0;
    std::array<double,ComputeTicks-1> computeMs{};
    UINT computeFrames = 0;
    UINT measurements = 0, overBudget = 0;
    float pressure = 0, windowPressure = 0;
    Sample window{};
    UINT windowMode = 0;
} raster;

static constexpr UINT PacketHeader = 2*sizeof(DxrScene::Scene::RasterPacket);
static constexpr UINT BillboardOffset = PacketHeader + Protocol::MaxInstances*sizeof(DxrScene::Scene::RasterPacket);
static constexpr UINT FeedbackUpload = BillboardOffset + Protocol::MaxBillboards*sizeof(Protocol::Billboard);
static constexpr UINT PacketStride = FeedbackUpload + 8 + FeedbackSize;

void CreateRasterRoot()
{
    auto& r = raster;
    if (r.root) return;
    D3D12_ROOT_PARAMETER params[10]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    for (UINT i : {1u,2u,3u,5u})
    {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor.ShaderRegister = i == 5 ? 3 : i-1;
    }
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[4].Constants = {1,0,2};
    params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[7].Descriptor.ShaderRegister = 1;
    D3D12_DESCRIPTOR_RANGE input{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,4,0,0};
    params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[8].DescriptorTable = {1,&input};
    params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[9].Constants = {2,0,5};
    rs.NumParameters = 10;
    rs.pParameters = params;
    ComPtr<ID3DBlob> blob;
    Check(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr),"raster root layout");
    Check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&r.root)),"raster root");
}

D3D12_GRAPHICS_PIPELINE_STATE_DESC RasterGraphics() const
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = raster.root.Get();
    p.VS = {DxrRasterVSShader,sizeof(DxrRasterVSShader)};
    p.PS = {DxrRasterPSShader,sizeof(DxrRasterPSShader)};
    p.SampleMask = UINT_MAX;
    p.SampleDesc.Count = 1;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
    p.DepthStencilState.FrontFace = p.DepthStencilState.BackFace = {
        D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    p.NumRenderTargets = 1;
    p.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
    p.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    p.BlendState.RenderTarget[0] = {FALSE,FALSE,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,D3D12_COLOR_WRITE_ENABLE_ALL};
    return p;
}

void CreateRasterVisibility(LogFunction log)
{
    auto& r = raster;
    CreateRasterRoot();
    D3D12_INDIRECT_ARGUMENT_DESC fields[4]{};
    fields[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    fields[0].Constant.RootParameterIndex = 4;
    fields[0].Constant.Num32BitValuesToSet = 2;
    fields[1].Type = fields[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
    fields[1].ShaderResourceView.RootParameterIndex = 2;
    fields[2].ShaderResourceView.RootParameterIndex = 3;
    fields[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC signature{40,4,fields,0};
    Check(device->CreateCommandSignature(&signature,r.root.Get(),IID_PPV_ARGS(&r.draws)),"raster draws");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = r.root.Get();
    cs.CS = {DxrCullSceneShader,sizeof(DxrCullSceneShader)};
    Check(device->CreateComputePipelineState(&cs,IID_PPV_ARGS(&r.cull)),"raster culling");
    cs.CS = {DxrBuildRasterHiZShader,sizeof(DxrBuildRasterHiZShader)};
    if (FAILED(device->CreateComputePipelineState(&cs,IID_PPV_ARGS(&r.hierarchy))))
        log("DX12 Hi-Z pipeline unavailable, using frustum culling only");
    auto p = RasterGraphics();
    Check(device->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&r.graphics)),"visibility pipeline");
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.NumDescriptors = 1;
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&r.rtv)),"visibility RTV");
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    Check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&r.dsv)),"visibility DSV");
    D3D12_HEAP_PROPERTIES memory{};
    memory.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = texWidth;
    d.Height = texHeight;
    d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Format = p.RTVFormats[0];
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    Check(device->CreateCommittedResource(&memory,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        nullptr,IID_PPV_ARGS(&r.visibility)),"visibility target");
    d.Format = p.DSVFormat;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    Check(device->CreateCommittedResource(&memory,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_DEPTH_WRITE,
        nullptr,IID_PPV_ARGS(&r.depth)),"visibility depth");
    device->CreateRenderTargetView(r.visibility.Get(),nullptr,r.rtv->GetCPUDescriptorHandleForHeapStart());
    device->CreateDepthStencilView(r.depth.Get(),nullptr,r.dsv->GetCPUDescriptorHandleForHeapStart());
    r.levels = MakeBuffer(68u*((texWidth+31)/32)*((texHeight+31)/32));
}

// Ray cameras use the counter header and G-buffer but never draw a
// visibility target. Keep shared resources alive when changing views.
void CreateRasterTargets()
{
    auto& r = raster;
    r.args = MakeBuffer(FeedbackOffset + 8 + FeedbackSize);
    r.readback = MakeBuffer(RasterReadbackStride*FrameSlots,true);
    D3D12_HEAP_PROPERTIES memory{};
    auto d = r.readback->GetDesc();
    for (auto& packets : r.uploadedPackets) packets.clear();
    d.Width = PacketStride*FrameSlots;
    memory.Type = D3D12_HEAP_TYPE_UPLOAD;
    Check(device->CreateCommittedResource(&memory,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,IID_PPV_ARGS(&r.upload)),"raster packet upload");
    if (uint64_t(texWidth)*texHeight > UINT_MAX/RasterSurfaceStride) throw std::runtime_error("oversized G-buffer");
    r.gbuffer = MakeBuffer(texWidth*texHeight*RasterSurfaceStride);
    r.deviceDepth = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R32_FLOAT);
    r.motion = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16_FLOAT);
}

void CreateRasterClouds()
{
    auto& r = raster;
    const UINT halfW = (texWidth + 1u) / 2u, halfH = (texHeight + 1u) / 2u;
    for (auto& h : r.cloudsHistory) h = CreateUavTexture(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT);
    r.cloudBaseVol = CreateUavTexture(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, 64);
    r.cloudDetailVol = CreateUavTexture(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 32);
    r.skyCloudLutTex = CreateUavTexture(256, 128, DXGI_FORMAT_R16G16B16A16_FLOAT);
    r.skyTransmittanceLut = CreateUavTexture(64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT);
}

// Read only the fenced slot. The fog interval includes any remaining queue wait.
void ReadRasterTime(const UINT* counters, UINT mode, const DxrScene::Scene& scene, LogFunction log)
{
    auto& r = raster;
    const auto& sample = r.samples[slot];
    const auto* frame = scene.Frame();
    if (!queryHeap || !timestampFreq || !sample.width || mode != counters[9] ||
        sample.width != activeWidth || sample.height != activeHeight ||
        sample.options != scene.RasterDisabled() || sample.perf != frame->Fx.DisabledOptimizations) return;
    if (r.windowMode != mode || r.window.width != sample.width || r.window.height != sample.height ||
        r.window.cameraRays != sample.cameraRays || r.window.options != sample.options || r.window.perf != sample.perf || r.window.epoch != sample.epoch ||
        (r.window.budget > 0) != (sample.budget > 0))
    {
        r.windowMode = mode;
        r.window = sample;
        r.measurements = r.overBudget = 0;
        r.secondary = {};
        r.pressure = r.windowPressure = 0;
        r.budgetSum = 0;
        std::fill_n(r.elapsed,RasterTicks-1,0.0);
        r.computeMs = {};
        r.computeFrames = 0;
    }
    uint64_t ticks[RasterTicks]{};
    std::memcpy(ticks,counters+16,sizeof(ticks));
    for (UINT i=0; i<RasterTicks-1; ++i) if (ticks[i+1]<ticks[i]) return;
    if (ticks[RasterTicks-1] == ticks[0]) return;
    ++lastTimings.sequence;
    lastTimings.frame = sample.frame;
    lastTimings.mode = mode;
    lastTimings.options = sample.options;
    lastTimings.perf = sample.perf;
    lastTimings.giMode = sample.giMode;
    for (UINT i=0; i<RasterTicks-1; ++i)
    {
        lastTimings.ms[i] = double(ticks[i+1]-ticks[i])*1000.0/double(timestampFreq);
        r.elapsed[i] += lastTimings.ms[i];
    }
    if (sample.computeTicksPerMs > 0)
    {
        uint64_t times[ComputeTicks];
        std::memcpy(times,counters+16+2*RasterTicks,sizeof(times));
        if (std::is_sorted(times,times+ComputeTicks))
        {
            for (UINT i=0;i<ComputeTicks-1;++i)
                r.computeMs[i] += double(times[i+1]-times[i])/sample.computeTicksPerMs;
            ++r.computeFrames;
        }
    }
    // Dynamic resolution may adjust the time allowance every few frames.
    // Normalize each sample against its own submitted target.
    const bool adaptive = !sample.cameraRays && sample.budget > 0 && mode == 22u &&
        !(sample.options & Protocol::RasterDisable::Adaptive);
    if (adaptive)
    {
        const double ratio = double(ticks[RasterTicks-1]-ticks[0])*1000.0/(double(timestampFreq)*sample.budget);
        r.budgetSum += ratio;
        // A 60-frame feedback interval lasts 12 s at 5 FPS. React to
        // sustained severe overruns early, ignoring isolated driver stalls.
        r.overBudget = ratio > 2.0 ? r.overBudget+1u : 0u;
        if (r.overBudget >= 6u)
        {
            r.pressure = (std::min)(1.f,r.pressure+0.125f);
            r.overBudget = 0;
        }
    }
    if (sample.cameraRays)
    {
        if (sample.giMode & 1024u)
        {
            r.secondary.worldHits += counters[0];
            ++r.secondary.worldFrames;
        }
        r.secondary.queued += (sample.giMode & 256u) != 0;
        r.secondary.cloudFrames += (sample.giMode & 2097152u) != 0;
        r.secondary.nrdFrames += (sample.giMode & 8388608u) != 0;
        r.secondary.compactFrames += (sample.giMode & 32768u) != 0;
        r.secondary.directFrames += (sample.giMode & RasterDirectHistory) != 0;
        r.secondary.lutFrames += (sample.giMode & 2097152u) && ((sample.giMode & RasterResetSky) || !(sample.frame & 3u));
        const auto* counts = counters + RasterCountsOffset/sizeof(UINT);
        r.secondary.waterJobs += counts[2];
        r.secondary.coveredFrames += counts[3] == 1u;
        r.secondary.submergedFrames += counts[3] == 2u;
        r.secondary.filmRays += counts[4];
        r.secondary.filmFallback += counts[5];
        r.secondary.filmCamera += counts[6];
        r.secondary.filmEnvironment += counts[7];
        r.secondary.hemisphereFrames += sample.hemisphere;
        r.secondary.mapFrames += (sample.hybrid & 1u) != 0;
        r.secondary.filmQueueFrames += (sample.hybrid & 2u) != 0;
        r.secondary.giFrames += (sample.hybrid & 4u) != 0;
        r.secondary.lampMaps += sample.lampMaps;
        r.secondary.refreshed += sample.refreshed;
        if (sample.giMode & RasterWavefront)
        {
            ++r.secondary.waveFrames;
            r.secondary.second += counts[0];
            r.secondary.third += counts[1];
        }
        r.secondary.held += counters[14];
        r.secondary.traced += counters[15];
        r.secondary.rays += counters[8];
        r.secondary.terminals += counters[11];
        r.secondary.cached += counters[10];
    }
    if (++r.measurements < 60) return;
    double total = 0;
    for (auto& ms : r.elapsed) { ms /= r.measurements; total += ms; }
    const double first = r.elapsed[10]+r.elapsed[11];
    log("DX12 GPU mode %u %ux%u disable %u perf %u (60 samples): visibility %.3f, grid/material %.3f, fog wait %.3f, direct %.3f, bounce %.3f, water %.3f, composite %.3f, filter %.3f, total %.3f ms, pressure %.2f",
        mode,sample.width,sample.height,sample.options,sample.perf,r.elapsed[0]+r.elapsed[1],r.elapsed[2],r.elapsed[3]+r.elapsed[4]+r.elapsed[5]+r.elapsed[6]+r.elapsed[7],
        r.elapsed[8],r.elapsed[9]+first+r.elapsed[12]+r.elapsed[13],r.elapsed[14],r.elapsed[15]+r.elapsed[17]+r.elapsed[18],r.elapsed[16],total,r.pressure);
    log("DX12 passes ms: join %.3f, clouds %.3f, fog %.3f, probes %.3f, bins %.3f, classify %.3f, first/unified %.3f, second %.3f, third %.3f, water %.3f, accumulate %.3f, final/post %.3f",
        r.elapsed[5],r.elapsed[3],r.elapsed[6],r.elapsed[7],r.elapsed[4],r.elapsed[9],first,r.elapsed[12],r.elapsed[13],r.elapsed[14],r.elapsed[15],r.elapsed[18]);
    log("DX12 shadow maps %.3f ms, clearcoat %.3f ms",r.elapsed[0],r.elapsed[17]);
    if (sample.cameraRays)
        log("DX12 first segment ms: diffuse/unified %.3f, glossy %.3f, primary and secondary water jobs %.0f/frame, water overhead %llu, submerged %llu frames",
            r.elapsed[10],r.elapsed[11],double(r.secondary.waterJobs)/r.measurements,
            r.secondary.coveredFrames,r.secondary.submergedFrames);
    if (r.computeFrames)
    {
        for (auto& ms : r.computeMs) ms /= r.computeFrames;
        log("DX12 async ms (%u frames): grid %.3f, probes %.3f, sky LUT %.3f, fog %.3f",
            r.computeFrames,r.computeMs[0],r.computeMs[1],r.computeMs[2],r.computeMs[3]);
        r.computeFrames = 0;
        r.computeMs = {};
    }
    log("DX12 GI changed cells: static %u, motion %u, light %u, history resets %u",
        r.geometryChanges,r.motionChanges,r.lightChanges,r.resets);
    r.geometryChanges = r.motionChanges = r.lightChanges = r.resets = 0;
    if (sample.cameraRays)
    {
        const auto& t = r.secondary;
        if (mode == 21u)
            log("DX12 Hybrid: maps %u/60, lamp maps %u (%u refreshed), film queue %u/60, material GI %u/60",
                t.mapFrames,t.lampMaps,t.refreshed,t.filmQueueFrames,t.giFrames);
        log("DX12 film mode %u (per frame): %.0f rays, sky camera %.0f, hemisphere %.0f, fallback %.0f, hemisphere bound %u/60",
            mode,double(t.filmRays)/r.measurements,double(t.filmCamera)/r.measurements,
            double(t.filmEnvironment)/r.measurements,double(t.filmFallback)/r.measurements,UINT(t.hemisphereFrames));
        log("DX12 bounce mode %u disable %u (per frame): held %.0f, traced %.0f, rays %.0f, diffuse endpoints %.0f, cached %.0f (%.1f%%), queued %u/60, world hits %.0f (%u/60 enabled), clouds %u/60, NRD %u/60, compact %u/60, wavefront %u/60, second %.0f, third %.0f, DI %u/60, sky LUT %u/60",
            mode,sample.options,double(t.held)/r.measurements,double(t.traced)/r.measurements,
            double(t.rays)/r.measurements,double(t.terminals)/r.measurements,double(t.cached)/r.measurements,
            t.terminals ? 100.0*double(t.cached)/double(t.terminals) : 0.0,UINT(t.queued),
            double(t.worldHits)/r.measurements,UINT(t.worldFrames),UINT(t.cloudFrames),UINT(t.nrdFrames),UINT(t.compactFrames),
            UINT(t.waveFrames),double(t.second)/r.measurements,double(t.third)/r.measurements,UINT(t.directFrames),UINT(t.lutFrames));
        r.secondary = {};
    }
    if (adaptive)
    {
        const double ratio = r.budgetSum/r.measurements;
        if (ratio < 0.86) r.pressure = (std::max)(0.f,r.pressure-0.125f);
        else if (ratio > 1.08 && r.pressure == r.windowPressure)
            r.pressure = (std::min)(1.f,r.pressure+0.125f);
        r.windowPressure = r.pressure;
    }
    std::fill_n(r.elapsed,RasterTicks-1,0.0);
    r.measurements = 0;
    r.budgetSum = 0;
}

// The ordinary diffuse shaders also support FastDiffuse at runtime.
// If the driver rejects a specialization, keep the compact dispatch path.
bool PrepareRasterDiffuse(bool wave, LogFunction log)
{
    auto& r = raster;
    auto& selected = wave ? r.diffuse[r.fastDiffuse].wave : r.diffuse[r.fastDiffuse].first;
    if (selected) return true;
    if (r.fastDiffuse && !r.fastDiffuseFailed)
    {
        try
        {
            return wave ? Pipeline(selected,log,"FastWaveDiffuse",DxrFastWaveDiffuseShader) :
                          Pipeline(selected,log,"FastDiffuseRasterBounce",DxrFastDiffuseRasterBounceShader);
        }
        catch (const std::exception& ex)
        {
            r.fastDiffuseFailed = true;
            log("DX12 fast diffuse specialization unavailable, using runtime selection: %s",ex.what());
        }
    }
    auto& generic = wave ? r.diffuse[0].wave : r.diffuse[0].first;
    const bool ready = wave ? Pipeline(generic,log,"WaveDiffuse",DxrWaveDiffuseShader) :
                              Pipeline(generic,log,"DiffuseRasterBounce",DxrDiffuseRasterBounceShader);
    if (ready && r.fastDiffuse) selected = generic;
    return ready;
}

bool PrepareRaster(const DxrScene::Scene& scene, UINT mode, bool cameraRays, bool rasterPrimary, bool hasWater, LogFunction log)
{
    auto& r = raster;
    if (r.failed) return false;
    try
    {
        if (!Pipeline(r.unpack,log,"ResolveVisibility",DxrResolveVisibilityShader) ||
            !Pipeline(r.shade,log,"ShadeRaster",DxrShadeRasterShader)) return false;
        if (mode >= 21u && (!Pipeline(r.accumulate,log,"AccumulateRaster",DxrAccumulateRasterShader) ||
                            !Pipeline(r.composite,log,"CompositeRaster",DxrCompositeRasterShader))) return false;
        if (cameraRays && !Pipeline(r.film,log,"ShadeRasterFilm",DxrShadeRasterFilmShader)) return false;
        if (mode >= 21u && hasWater)
        {
            if (!Pipeline(r.shadeWater,log,"ShadeRasterWater",DxrShadeRasterWaterShader)) return false;
            // Each pixel contributes at most one water job. Only independent
            // cameras can hit water on secondary paths. A terminal hit reuses
            // its wavefront slot, so never replace a buffer still in flight.
            const uint64_t pixels = uint64_t(texWidth)*texHeight;
            if (pixels > UINT_MAX/RasterSurfaceStride) throw std::runtime_error("oversized water queue");
            if (!r.waterJobs) r.waterJobs = MakeBuffer(UINT(pixels*4));
            if (!r.waterArgs) r.waterArgs = MakeBuffer(2*sizeof(D3D12_DISPATCH_ARGUMENTS));
            if (cameraRays && !r.pathStates) r.pathStates = MakeBuffer(UINT(pixels*24));
        }
        const auto options = scene.RasterDisabled();
        const bool compact = mode >= 21u && indirect && (options & Protocol::RasterExperiment::CompactedBounce) &&
            !(options & Protocol::RasterExperiment::ForceQueue);
        r.nrdReady = false;
        if (mode >= 21u && !r.filterFailed && !(scene.RasterDisabled() & Protocol::RasterDisable::Spatial))
        {
            try
            {
                if (!Pipeline(r.filter,log,"FilterRaster",DxrFilterRasterShader)) return false;
                if ((scene.RasterDisabled() & Protocol::RasterExperiment::DemodFilter) && !r.filterWide)
                    Pipeline(r.filterWide,log,"FilterRasterWide",DxrFilterRasterWideShader);
                if ((scene.RasterDisabled() & Protocol::RasterExperiment::DemodFilter) && r.filterWide && !r.filterFinal)
                    Pipeline(r.filterFinal,log,"FilterRasterFinal",DxrFilterRasterFinalShader);
            }
            catch (const std::exception& ex)
            {
                r.filterFailed = true;
                log("DX12 spatial filter unavailable, using temporal only: %s",ex.what());
            }
            // Allocate for the shared target capacity. FSR changes its active
            // rectangle without draining the GPU or replacing these targets.
            if (r.filter && compact && !r.compactFailed && !r.nrdPipeFailed &&
                !(options & Protocol::RasterExperiment::NoNrd) &&
                nrd.Initialize(device, texWidth, texHeight, log))
            {
                try
                {
                    r.nrdReady = Pipeline(r.prepareNrd,log,"PrepareNrd",DxrPrepareNrdShader) &&
                        Pipeline(r.resolveNrd,log,"ResolveNrd",DxrResolveNrdShader) &&
                        Pipeline(r.resolveRawNrd,log,"ResolveRawNrd",DxrResolveRawNrdShader);
                }
                catch (const std::exception& ex)
                {
                    r.nrdPipeFailed = true;
                    log("NRD bridge shaders unavailable, falling back to SVGF: %s",ex.what());
                }
            }
        }
        if (mode >= 21u && (scene.RasterDisabled() & Protocol::RasterExperiment::PostFx) &&
            (!r.postFxExtract || !r.postFxCombine) && !r.postFxFailed)
        {
            try
            {
                Pipeline(r.postFxExtract,log,"PostFxExtract",DxrPostFxExtractShader);
                Pipeline(r.postFxCombine,log,"PostFxCombine",DxrPostFxCombineShader);
            }
            catch (const std::exception& ex)
            {
                r.postFxFailed = true;
                log("DX12 PostFX unavailable: %s",ex.what());
            }
        }
        if (mode >= 21u && !(scene.RasterDisabled() & Protocol::RasterExperiment::NoClouds) &&
            (!r.cloudVolume || !r.skyCloudLut || !r.renderClouds) && !r.cloudsFailed)
        {
            try
            {
                if (!r.cloudBaseVol) CreateRasterClouds();
                Pipeline(r.cloudVolume,log,"BuildCloudVolume",DxrCloudVolumeShader);
                Pipeline(r.skyCloudLut,log,"UpdateSkyCloudLut",DxrSkyCloudLutShader);
                Pipeline(r.renderClouds,log,"RenderClouds",DxrRenderCloudsShader);
            }
            catch (const std::exception& ex)
            {
                r.cloudsFailed = true;
                log("DX12 volumetric clouds unavailable: %s",ex.what());
            }
        }
        if (mode >= 21u && !r.farGraphics && !r.farFailed)
        {
            try
            {
                CreateRasterRoot();
                D3D12_GRAPHICS_PIPELINE_STATE_DESC fp{};
                fp.pRootSignature = r.root.Get();
                fp.VS = { DxrFarHorizonVSShader, sizeof(DxrFarHorizonVSShader) };
                fp.PS = { DxrFarHorizonPSShader, sizeof(DxrFarHorizonPSShader) };
                fp.SampleMask = UINT_MAX;
                fp.SampleDesc.Count = 1;
                fp.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                fp.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                fp.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                fp.RasterizerState.DepthClipEnable = TRUE;
                fp.DepthStencilState.DepthEnable = TRUE;
                fp.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
                fp.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
                fp.DepthStencilState.FrontFace = fp.DepthStencilState.BackFace = {
                    D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
                fp.NumRenderTargets = 1;
                fp.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
                fp.DSVFormat = DXGI_FORMAT_D32_FLOAT;
                fp.BlendState.RenderTarget[0] = { FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
                    D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL };
                Check(device->CreateGraphicsPipelineState(&fp, IID_PPV_ARGS(&r.farGraphics)), "far horizon pipeline");
                D3D12_DESCRIPTOR_HEAP_DESC hd{};
                hd.NumDescriptors = 1;
                hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.farRtv)), "far horizon RTV");
                hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
                Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.farDsv)), "far horizon DSV");
                D3D12_HEAP_PROPERTIES mem{ D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = texWidth;
                td.Height = texHeight;
                td.DepthOrArraySize = td.MipLevels = td.SampleDesc.Count = 1;
                td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                Check(device->CreateCommittedResource(&mem, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&r.farTarget)), "far horizon target");
                td.Format = DXGI_FORMAT_D32_FLOAT;
                td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
                Check(device->CreateCommittedResource(&mem, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&r.farDepth)), "far horizon depth");
                device->CreateRenderTargetView(r.farTarget.Get(), nullptr, r.farRtv->GetCPUDescriptorHandleForHeapStart());
                device->CreateDepthStencilView(r.farDepth.Get(), nullptr, r.farDsv->GetCPUDescriptorHandleForHeapStart());
            }
            catch (const std::exception& ex)
            {
                r.farFailed = true;
                log("DX12 far horizon raster unavailable: %s", ex.what());
            }
        }
        // Visibility/debug views do not consume the bounce histories.
        // Allocate on first use and retain across mode changes for in-flight lists.
        const bool newTargets = !r.upload;
        if (newTargets) CreateRasterTargets();
        bool grew = newTargets;
        if (mode >= 21u)
        {
            auto ensureSignal = [&](ComPtr<ID3D12Resource>& signal)
            {
                if (signal) return;
                signal = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
                grew = true;
            };
            for (auto& h : r.history) ensureSignal(h);
            for (auto& m : r.moments) ensureSignal(m);
            if (compact) for (auto& h : r.specHistory) ensureSignal(h);
            if (r.nrdReady || r.filterFinal || (options & Protocol::RasterExperiment::PostFx))
                ensureSignal(r.filterScratch);
        }
        if (grew)
        {
            const UINT stride = RasterSurfaceStride + 8u + (r.history[0] ? 32u : 0u) +
                (r.specHistory[0] ? 16u : 0u) + (r.filterScratch ? 8u : 0u);
            log("DX12 G-buffer and guides %ux%u, %.1f MiB",texWidth,texHeight,double(texWidth)*texHeight*stride/1048576.0);
        }
        if (r.exportGuides && !r.diffuseAlbedo)
        {
            r.diffuseAlbedo = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
            r.specularAlbedo = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
            r.normalRoughness = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        if (cameraRays && (scene.RasterDisabled() & Protocol::RasterExperiment::WorldCache) &&
            !r.worldCache && !r.worldFailed)
        {
            try { r.worldCache = MakeBuffer(2u * 1048576u * 16u); }
            catch (const std::exception& ex)
            {
                r.worldFailed = true;
                log("DX12 world cache unavailable, using direct evaluation: %s",ex.what());
            }
        }
        // Retain both variants when the host changes the light transport mask.
        r.fastDiffuse = cameraRays && (options & Protocol::RasterExperiment::FastDiffuse);
        auto& diffuse = r.diffuse[r.fastDiffuse];
        // Wait for the selected shaders before compiling a fallback. An existing
        // unified pipeline can still render during a live switch to compact queues.
        if (compact && !diffuse.compactReady && !r.compactFailed)
        {
            try
            {
                if (Pipeline(r.classifyBounce,log,"ClassifyRasterBounce",DxrClassifyRasterBounceShader) &&
                    PrepareRasterDiffuse(false,log) &&
                    Pipeline(r.glossyBounce,log,"GlossyRasterBounce",DxrGlossyRasterBounceShader))
                {
                    if (!r.endpoints)
                    {
                        const uint64_t bytes = uint64_t(texWidth)*texHeight*4;
                        if (bytes > 160ull*1024*1024) throw std::runtime_error("endpoint buffer above 160 MiB");
                        r.endpoints = MakeBuffer(UINT(bytes));
                    }
                    for (auto& args : r.dispatchArgs) if (!args) args = MakeBuffer(24);
                    diffuse.compactReady = true;
                    log("DX12 compacted diffuse/glossy bounce ready");
                }
            }
            catch (const std::exception& ex)
            {
                r.compactFailed = true;
                log("DX12 compacted bounce unavailable, using unified pass: %s",ex.what());
            }
        }
        if (compact && !diffuse.compactReady && !r.compactFailed && !r.bounce) return false;
        r.useCompact = compact && diffuse.compactReady;
        // Independent PT uses the continuation queues from the first frame.
        const bool wave = r.useCompact && cameraRays && mode == 22u && !(options & Protocol::RasterDisable::BounceQueue);
        if (wave && !diffuse.waveReady && !r.waveFailed)
        {
            try
            {
                if (PrepareRasterDiffuse(true,log) &&
                    Pipeline(r.waveGlossy,log,"WaveGlossy",DxrWaveGlossyShader) &&
                    Pipeline(r.waveSecond,log,"WaveSecond",DxrWaveSecondShader) &&
                    Pipeline(r.waveThird,log,"WaveThird",DxrWaveThirdShader))
                {
                    const uint64_t pixels = uint64_t(texWidth)*texHeight;
                    if (pixels > (1ull<<24) || pixels*28 > 384ull*1024*1024) throw std::runtime_error("path buffers above 384 MiB");
                    if (!r.pathStates) r.pathStates = MakeBuffer(UINT(pixels*24));
                    if (!r.continuations) r.continuations = MakeBuffer(UINT(pixels*4));
                    diffuse.waveReady = true;
                    log("DX12 wavefront PT ready, %.1f MiB",double(pixels)*28/1048576);
                }
            }
            catch (const std::exception& ex)
            {
                r.waveFailed = true;
                log("DX12 wavefront unavailable, using unified PT: %s",ex.what());
            }
        }
        if (wave && !diffuse.waveReady && !r.waveFailed && !r.bounce) return false;
        r.useWave = wave && diffuse.waveReady;
        if (mode >= 21u && (!r.useCompact || (mode == 22u && !r.useWave)) &&
            !Pipeline(r.bounce,log,"TraceRasterBounce",DxrTraceRasterBounceShader)) return false;

        if (cameraRays && !r.directHistory[0] && !r.directFailed && !(scene.RasterDisabled() & Protocol::RasterDisable::Reservoirs))
        {
            try
            {
                auto first = MakeBuffer(texWidth*texHeight*8);
                r.directHistory[1] = MakeBuffer(texWidth*texHeight*8);
                r.directHistory[0] = std::move(first);
            }
            catch (const std::exception& ex)
            {
                r.directFailed = true;
                log("DX12 direct light history unavailable: %s",ex.what());
            }
        }
        if (cameraRays && !r.billboardMasks && !r.binFailed)
        {
            try
            {
                if (Pipeline(r.binBillboards,log,"BinBillboards",DxrBinBillboardsShader))
                    r.billboardMasks = MakeBuffer(((texWidth+63)/64)*((texHeight+63)/64)*256);
            }
            catch (const std::exception& ex)
            {
                r.binFailed = true;
                log("DX12 billboard bins unavailable: %s",ex.what());
            }
        }
        if ((!cameraRays || rasterPrimary) && !r.visibility && !r.visibilityFailed)
        {
            try
            {
                CreateRasterVisibility(log);
                log("DX12 raster visibility and depth %ux%u, %.1f MiB",texWidth,texHeight,double(texWidth)*texHeight*20/1048576.0);
            }
            catch (const std::exception& ex)
            {
                r.visibilityFailed = true;
                log("DX12 raster visibility unavailable, using ray primary: %s",ex.what());
                if (!cameraRays && mode < 21u) throw;
            }
        }
        void* data = nullptr;
        r.canReduce = false;
        scene.DetailViewport(activeHeight);
        if (r.pending[slot])
        {
            D3D12_RANGE read{slot*RasterReadbackStride,(slot+1u)*RasterReadbackStride}, none{};
            if (SUCCEEDED(r.readback->Map(0,&read,&data)))
            {
                const auto* v = static_cast<const UINT*>(data)+slot*(RasterReadbackStride/sizeof(UINT));
                ReadRasterTime(v,mode,scene,log);
                const auto& sample = r.samples[slot];
                const UINT reference = v[1]+v[2]+v[3]+v[4];
                const auto* frame = scene.Frame();
                // Independent cameras never read the game's depth. Counter 5
                // counts their resolved solid pixels from the TLAS.
                // Mode 23 still requires its original depth agreement test.
                const bool independent = Protocol::IndependentCamera(mode,sample.options);
                if (independent && scene.DetailEnabled() && sample.epoch==frame->SceneEpoch &&
                    mode==v[9] && frame->FrameIndex-sample.frame<=FrameSlots)
                    scene.ReadDetailFeedback(v+FeedbackReadback/4);
                const bool covered = independent ? v[5] != 0 :
                    mode == Protocol::ReducedRasterView && reference && v[1] >= 0.95 * reference;
                r.canReduce = covered && v[9] == mode && frame->FrameIndex-sample.frame <= FrameSlots &&
                    frame->SceneEpoch == sample.epoch && (frame->Flags & Protocol::ReflectionFlags::HistoryValid) &&
                    sample.width == activeWidth && sample.height == activeHeight && sample.options == scene.RasterDisabled();
                if (r.reports++ % 120 == 0 || r.reportMode != v[9] || r.reportReduced != r.canReduce)
                {
                    r.reportMode = v[9];
                    r.reportReduced = r.canReduce;
                    const bool rayPrimary = sample.cameraRays && !(sample.giMode & 65536u);
                    log("DX12 coverage mode %u: draws %u/%u, matched %u, missing %u, farther %u, nearer %u, raster only %u, water %u, alpha retraces %u, Hi-Z rejected %u, GI reused %u, paths shortened %u, match %.1f%%, reduce %u",
                        v[9],rayPrimary ? 0u : v[0]+v[10],rayPrimary ? 0u : v[8],
                        v[1],v[2],v[3],v[4],v[5],v[6],v[7],rayPrimary ? 0u : v[11],
                        v[9] == 16u ? 0u : v[12],v[9] == 16u ? 0u : v[13],
                        reference ? 100.0*v[1]/reference : 0.0,UINT(r.canReduce));
                    if (v[9] >= 21u)
                        log("DX12 secondary pixels mode %u: held %u, traced %u",v[9],v[14],v[15]);
                    if (v[9] == 16u)
                    {
                        const UINT confirmed = v[12] >> 16, empty = v[13] & 65535u, same = v[13] >> 16;
                        log("DX12 depth probes: disagreements %u, TLAS matches game %u (empty %u, same triangle %u, other triangle %u)",
                            v[12] & 65535u,confirmed,empty,same,confirmed-empty-same);
                        for (UINT i=14; i<=15; ++i)
                            if (const UINT code = v[i])
                                log("DX12 nearest %s at UV %.3f %.3f, distance %.2f m (capped at 163.82 m)",
                                    i == 14 ? "missing" : "farther",(double(code&511u)+0.5)/512.0,
                                    (double((code>>9)&511u)+0.5)/512.0,(16383u-(code>>18))*0.01);
                    }
                }
                r.readback->Unmap(0,&none);
            }
            r.pending[slot] = false;
        }
        if (!cameraRays || rasterPrimary) r.uploadedPackets[slot].reserve(scene.PlacedInstances());
        D3D12_RANGE none{};
        Check(r.upload->Map(0,&none,&data),"raster packet map");
        auto* bytes = static_cast<uint8_t*>(data)+PacketStride*slot;
        std::memset(bytes,0,64);
        const uint32_t report=cameraRays && scene.DetailEnabled() ? (scene.DetailReflections()?3u:1u) : 0u;
        std::memcpy(bytes+FeedbackUpload,&report,4);
        if (report) std::memset(bytes+FeedbackUpload+4,0,FeedbackSize);
        const bool useRasterPackets = (!cameraRays || rasterPrimary) && !r.visibilityFailed && r.visibility && r.draws;
        r.count = useRasterPackets ? scene.RasterPackets(reinterpret_cast<DxrScene::Scene::RasterPacket*>(bytes+PacketHeader),mode==15,r.uploadedPackets[slot]) : 0u;
        // Particles follow the camera frame, even when the mesh serial is unchanged.
        r.billboardCount = cameraRays ? scene.CopyBillboards(bytes+BillboardOffset) : 0u;
        std::memcpy(bytes+32,&r.count,4);
        std::memcpy(bytes+36,&mode,4);
        r.upload->Unmap(0,nullptr);
        // When RasterPrimary is toggled live, static meshes re-upload with RasterEpoch.
        // Fall back to TLAS primary until raster packets are ready instead of dropping the camera.
        return cameraRays ? scene.PlacedInstances() != 0 : r.count != 0;
    }
    catch (const std::exception& ex)
    {
        r.failed = true;
        log("DX12 raster unavailable, retaining normal output: %s",ex.what());
        return false;
    }
}

#include "dxrhybrid.inl"

void DrawVisibility(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene, UINT64 camera)
{
    auto& r = raster;
    const UINT64 offset = slot*PacketStride;
    auto* args = r.args.Get();
    BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,false);
    cmd->CopyBufferRegion(args,0,r.upload.Get(),offset,64);
    cmd->CopyBufferRegion(args,FeedbackOffset,r.upload.Get(),offset+FeedbackUpload,
        4u+(scene.DetailEnabled()?FeedbackSize:0u));
    BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,true);
    if (r.billboardCount)
    {
        auto* billboards = scene.BillboardBuffer();
        BufferUse(cmd,billboards,D3D12_RESOURCE_STATE_COPY_DEST,false,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->CopyBufferRegion(billboards,0,r.upload.Get(),offset+BillboardOffset,r.billboardCount*sizeof(Protocol::Billboard));
        BufferUse(cmd,billboards,D3D12_RESOURCE_STATE_COPY_DEST,true,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (!r.count || !r.visibility || !r.draws) return;
    cmd->SetComputeRootSignature(r.root.Get());
    cmd->SetComputeRootConstantBufferView(0,camera);
    cmd->SetComputeRootShaderResourceView(1,scene.InstanceMetaBuffer()->GetGPUVirtualAddress());
    cmd->SetComputeRoot32BitConstant(4,r.count,0);
    cmd->SetComputeRootShaderResourceView(5,r.upload->GetGPUVirtualAddress()+offset+PacketHeader);
    cmd->SetComputeRootUnorderedAccessView(6,args->GetGPUVirtualAddress());
    cmd->SetComputeRootUnorderedAccessView(7,r.levels->GetGPUVirtualAddress());
    cmd->SetComputeRootDescriptorTable(8,GpuHandle(21));
    const auto color = r.rtv->GetCPUDescriptorHandleForHeapStart();
    const auto depth = r.dsv->GetCPUDescriptorHandleForHeapStart();
    const D3D12_VIEWPORT viewport{0,0,float(activeWidth),float(activeHeight),0,1};
    const D3D12_RECT rect{0,0,LONG(activeWidth),LONG(activeHeight)};
    cmd->RSSetViewports(1,&viewport);
    cmd->RSSetScissorRects(1,&rect);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->SetGraphicsRootSignature(r.root.Get());
    cmd->SetGraphicsRootConstantBufferView(0,camera);
    cmd->SetGraphicsRootShaderResourceView(1,scene.InstanceMetaBuffer()->GetGPUVirtualAddress());
    auto draw = [&](UINT phase)
    {
        cmd->SetComputeRoot32BitConstant(9,phase,0);
        cmd->SetPipelineState(r.cull.Get());
        cmd->Dispatch((r.count+63)/64,1,1);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r.visibility.Get();
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cmd->ResourceBarrier(1,&b);
        if (phase != 2)
        {
            const float clear[4]{};
            cmd->ClearRenderTargetView(color,clear,0,nullptr);
            cmd->ClearDepthStencilView(depth,D3D12_CLEAR_FLAG_DEPTH,0,0,0,nullptr);
        }
        cmd->OMSetRenderTargets(1,&color,FALSE,&depth);
        cmd->SetPipelineState(r.graphics.Get());
        cmd->ExecuteIndirect(r.draws.Get(),r.count,args,phase == 2 ? 64+40*r.count : 64,args,phase == 2 ? 40 : 0);
        cmd->OMSetRenderTargets(0,nullptr,FALSE,nullptr);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
        cmd->ResourceBarrier(1,&b);
        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
    };
    const bool hiz = r.hierarchy && r.count >= 256 && !(scene.RasterDisabled() & Protocol::RasterDisable::HiZ);
    draw(hiz ? 1 : 0);
    if (hiz)
    {
        UavBarrier(cmd,r.levels.Get());
        cmd->SetPipelineState(r.hierarchy.Get());
        cmd->Dispatch((activeWidth+31)/32,(activeHeight+31)/32,1);
        UavBarrier(cmd,r.levels.Get());
        draw(2);
    }
}

void DrawFarHorizon(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene, UINT64 camera)
{
    auto& r = raster;
    if (!r.farGraphics || !r.farTarget || !r.farDepth || !r.root) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r.farTarget.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cmd->ResourceBarrier(1, &b);
    const auto rtvH = r.farRtv->GetCPUDescriptorHandleForHeapStart();
    const auto dsvH = r.farDsv->GetCPUDescriptorHandleForHeapStart();
    const float clear[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    cmd->ClearRenderTargetView(rtvH, clear, 0, nullptr);
    cmd->ClearDepthStencilView(dsvH, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    const uint32_t idxCount = scene.FarHorizonIndexCount();
    if (idxCount >= 3 && scene.FarHorizonVB() && scene.FarHorizonIB())
    {
        const D3D12_VIEWPORT vp{ 0, 0, float(activeWidth), float(activeHeight), 0, 1 };
        const D3D12_RECT sc{ 0, 0, LONG(activeWidth), LONG(activeHeight) };
        cmd->RSSetViewports(1, &vp);
        cmd->RSSetScissorRects(1, &sc);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->OMSetRenderTargets(1, &rtvH, FALSE, &dsvH);
        cmd->SetGraphicsRootSignature(r.root.Get());
        cmd->SetGraphicsRootConstantBufferView(0, camera);
        cmd->SetGraphicsRootShaderResourceView(2, scene.FarHorizonVB()->GetGPUVirtualAddress());
        cmd->SetGraphicsRootShaderResourceView(3, scene.FarHorizonIB()->GetGPUVirtualAddress());
        cmd->SetPipelineState(r.farGraphics.Get());
        cmd->DrawInstanced(idxCount, 1, 0, 0);
        cmd->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd->ResourceBarrier(1, &b);
}
