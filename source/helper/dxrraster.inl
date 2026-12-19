// Private members of Pass. Draw packet uploads and telemetry follow the
// direct queue's fenced frame slots. Visibility and history stay on that queue.
static constexpr UINT RasterSurfaceStride = 10u * sizeof(uint32_t);
static constexpr UINT LampReadback = 64u + (RasterTicks+ComputeTicks) * sizeof(uint64_t);
static constexpr UINT ProbeReadback = LampReadback + LampTicks*sizeof(uint64_t);
static constexpr UINT SplitReadback = ProbeReadback + ProbeTicks*sizeof(uint64_t);
static constexpr UINT FinalReadback = SplitReadback + SplitTicks*sizeof(uint64_t);
static constexpr UINT InvocationReadback = FinalReadback + FinalTicks*sizeof(uint64_t);
static constexpr UINT RasterCountsOffset = InvocationReadback + SplitTicks*sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
static_assert(SplitTicks==RasterTimings::InvocationCount);
static_assert(RasterDrawBytes == 2*sizeof(D3D12_GPU_VIRTUAL_ADDRESS) + 2*sizeof(UINT) + sizeof(D3D12_DRAW_ARGUMENTS));
static constexpr UINT FeedbackOffset = 64 + 2*RasterDrawBytes*Protocol::MaxInstances;
static_assert(42u + 9u*MaxHitBatches <= FeedbackOffset/4); // Retired draw words in dxrhitqueue.hlsli.
static_assert(FeedbackOffset/4==655376); // GeometryHeader in dxrreflections.hlsl
static constexpr UINT FeedbackSize = sizeof(Protocol::Detail::Feedback);
static constexpr UINT FeedbackReadback = RasterCountsOffset + 32u;
static constexpr UINT FrameCounterOffset = FeedbackOffset + 8 + FeedbackSize;
static_assert(FrameCounterOffset/4 == 655376+2+7*512);
static constexpr UINT FrameCounterWords = UINT(RasterTimings::EventCount);
static_assert(FrameCounterWords == 112);
static constexpr UINT SourceWords = 8;
static constexpr UINT GroupStart = FrameCounterWords + Protocol::MaxLights*SourceWords;
static constexpr UINT GroupWords = 5;
static_assert(ProfileGroupWords == 6*GroupWords);
static_assert(HiZCandidatesIndex+1 == HiZOversizeIndex && HiZOversizeIndex < RasterTimings::SamplingCount);
#define DXR_EVENT_CHECK(symbol,index,column) static_assert(std::string_view(RasterTimings::SamplingNames[symbol]) == #column);
DXR_PT_EVENTS(DXR_EVENT_CHECK)
#undef DXR_EVENT_CHECK
static constexpr UINT SamplingStart = GroupStart + ProfileGroupWords;
static constexpr UINT FrameCounterBytes = (SamplingStart + UINT(RasterTimings::SamplingCount))*sizeof(UINT);
static constexpr UINT FrameCounterReadback = FeedbackReadback + FeedbackSize;
static constexpr UINT RasterReadbackStride = (FrameCounterReadback + FrameCounterBytes + 7u)&~7u;
struct CameraRoute
{
    UINT width, height, mode, splitMask, filmList, filmSlots, features, sampling;
    bool operator==(const CameraRoute&) const = default;
};

struct RasterState
{
    std::vector<DxrScene::Scene::RasterPacket> uploadedPackets[FrameSlots];
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12CommandSignature> draws;
    ComPtr<ID3D12PipelineState> cull, graphics, farGraphics, unpack, shade, bounce, accumulate, film, optics, composite, filter, filterWide, filterFinal;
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
    ComPtr<ID3D12Resource> diagnostic;
    ComPtr<ID3D12Resource> worldCache, endpoints, dispatchArgs[3];
    ComPtr<ID3D12PipelineState> shadeWater;
    ComPtr<ID3D12Resource> waterJobs, waterArgs;
    bool filmScratchFailed = false;
    struct ShadowMaps
    {
        ComPtr<ID3D12Resource> atlas, depth;
        ComPtr<ID3D12DescriptorHeap> rtv, dsv;
        ComPtr<ID3D12PipelineState> cull, draw;
        LampShadowCache lamps;
        SunCache sun;
        std::vector<DxrScene::LampCaster> casters;
        bool failed = false;
    } shadows;
    ComPtr<ID3D12PipelineState> classifyBounce, glossyBounce;
    ComPtr<ID3D12PipelineState> waveGlossy, waveSecond, waveThird, binBillboards;
    struct SplitPasses
    {
        ComPtr<ID3D12Resource> hits,solarArgs;
        ComPtr<ID3D12PipelineState> shade,shadePt,solar,intersectSecond,shadeSecond,intersectFilm,shadeFilm;
        ComPtr<ID3D12PipelineState> intersectDiffuse,shadeDiffuse,intersectGlossy,shadeGlossy;
        UINT mask=0, failedPasses=0;
        bool failed=false;
    } split;
    struct DiffuseVariant
    {
        ComPtr<ID3D12PipelineState> first, wave;
        bool compactReady = false, waveReady = false;
    } diffuse[2], queuedFirst;
    bool fastDiffuse = false, fastDiffuseFailed = false;
    ComPtr<ID3D12Resource> pathStates, continuations, directHistory[2], billboardMasks;
    bool waveFailed = false, binFailed = false, directFailed = false;
    uint32_t cloudEpoch = 0;
    uint32_t geometryKeys[256]{}, movingKeys[256]{}, lightKeys[256]{};
    UINT geometryChanges = 0, motionChanges = 0, lightChanges = 0, resets = 0;
    Protocol::IrradianceGrid irradiance[2]{};
    Protocol::IrradianceHistory irradianceHistory{};
    bool haveIrradiance = false;
    UINT fineChanges = 0, fineFrames = 0;
    uint32_t baseCells[256]{};
    float cloudEye[3]{};
    bool compactFailed = false;
    bool useCompact = false, useWave = false;
    bool worldFailed = false;
    UINT worldBytes = 0;
    ComPtr<ID3D12PipelineState> hierarchy;
    ComPtr<ID3D12Resource> visibility, depth, gbuffer, args, upload, readback, history[2], specHistory[2], filterScratch, moments[2];
    ComPtr<ID3D12DescriptorHeap> rtv, dsv;
    bool failed = false, visibilityFailed = false, filterFailed = false, canReduce = false, pending[FrameSlots]{};
    UINT lastQuality = 0, lastPerf = 0, lastDomains = DefaultDomains;
    Protocol::CameraPathPolicy lastPathPolicy{};
    CameraRoute reportedRoute{};
    UINT count = 0, billboardCount = 0, lastMode = 0, lastGiMode = 0, lastSampling = 0, lastFrame = 0, lastWidth = 0, lastHeight = 0;
    float lastCameraTarget = 0;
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
        UINT hybrid, sampling, lampMaps, refreshed;
        bool census, profile;
        UINT lights, placed, billboards;
        UINT lampNear, lampMedium, lampFar, overlays, staticFaces, movingFaces, fallbackFaces;
        UINT sunMask, sunPixels[SunCache::Count];
        double probeTicksPerMs;
        UINT splitMask, dormant, changedKeys, rebuilt, deferred, lateSun, rotatedSun, filmSlots;
        bool measureThreads;
        UINT batches, worldCacheBytes, domains;
        Protocol::CameraPathPolicy pathPolicy;
    } samples[FrameSlots]{};
    struct SourceFrame
    {
        std::vector<Protocol::Light> lamps;
        UINT selected[2]{}, refresh=0, farGuides=0, signGuides=0, windows=0, geometry=0, motion=0;
        std::array<bool,Protocol::MaxLights> reachable{};
        std::array<uint32_t,Protocol::MaxLights> bindings{};
    } sources[FrameSlots];
    LightDemand demand;
    ReceiverVolume receivers;
    struct SecondaryTotals
    {
        uint64_t held, traced, rays, terminals, cached, queued, worldHits, worldFrames, cloudFrames, nrdFrames, compactFrames;
        uint64_t waveFrames, second, third, directFrames, lutFrames, waterJobs, coveredFrames, submergedFrames;
        uint64_t filmRays, filmFallback, filmCamera, filmEnvironment, hemisphereFrames;
        UINT mapFrames, filmQueueFrames, giFrames, lampMaps, refreshed;
        uint64_t events[FrameCounterWords], totals[12];
        UINT sampled, firstFrame;
        double gpu[60], peak, worst[RasterTicks-1], stage[RasterTicks-1][60];
        double sampledGpu, regularGpu;
        double opticsSetupMs, compositeRasterMs, finalTailMs;
        UINT finalSamples;
        UINT peakFrame, lastCensus;
    } secondary{};
    double elapsed[RasterTicks-1]{}, budgetSum = 0;
    std::array<double,ComputeTicks-1> computeMs{};
    UINT computeFrames = 0;
    UINT measurements = 0, overBudget = 0;
    CameraBudget cameraBudget{};
    float pressure = 0, windowPressure = 0;
    Sample window{};
    UINT windowMode = 0;
} raster;

static constexpr UINT PacketHeader = 2*sizeof(DxrScene::Scene::RasterPacket);
static constexpr UINT BillboardOffset = PacketHeader + Protocol::MaxInstances*sizeof(DxrScene::Scene::RasterPacket);
static constexpr UINT FeedbackUpload = BillboardOffset + Protocol::MaxBillboards*sizeof(Protocol::Billboard);
static constexpr UINT FrameCounterUpload = FeedbackUpload + 8 + FeedbackSize;
static constexpr UINT PacketStride = (FrameCounterUpload + FrameCounterBytes + 15u)&~15u;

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
    params[9].Constants = {2,0,20};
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
    // D3D12 requires increasing root parameter indices. EmitDraw writes
    // this same layout for both visibility phases and all shadow views.
    fields[0].Type = fields[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
    fields[0].ShaderResourceView.RootParameterIndex = 2;
    fields[1].ShaderResourceView.RootParameterIndex = 3;
    fields[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    fields[2].Constant.RootParameterIndex = 4;
    fields[2].Constant.Num32BitValuesToSet = 2;
    fields[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC signature{RasterDrawBytes,4,fields,0};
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
    r.args = MakeBuffer(FrameCounterOffset + FrameCounterBytes);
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

// Read only the fenced slot. Join and fog have separate direct queue intervals.
void ReadRasterTime(const UINT* counters, UINT mode, const DxrScene::Scene& scene, LogFunction log)
{
    auto& r = raster;
    const auto& sample = r.samples[slot];
    const auto* frame = scene.Frame();
    if (!queryHeap || !timestampFreq || !sample.width || mode != counters[9] ||
        sample.width != activeWidth || sample.height != activeHeight ||
        sample.options != scene.RasterDisabled() || sample.perf != frame->Fx.DisabledOptimizations) return;
    if (r.windowMode != mode || r.window.width != sample.width || r.window.height != sample.height ||
        r.window.pathPolicy != sample.pathPolicy ||
        r.window.domains != sample.domains || r.window.sampling != sample.sampling || r.window.cameraRays != sample.cameraRays ||
        r.window.profile != sample.profile || r.window.options != sample.options ||
        r.window.splitMask != sample.splitMask || r.window.filmSlots != sample.filmSlots ||
        ((r.window.hybrid ^ sample.hybrid) & HybridInfo::Film) ||
        r.window.perf != sample.perf || r.window.epoch != sample.epoch ||
        (sample.cameraRays ? r.window.budget != sample.budget : (r.window.budget > 0) != (sample.budget > 0)))
    {
        r.windowMode = mode;
        r.window = sample;
        r.measurements = r.overBudget = 0;
        r.secondary = {};
        r.geometryChanges = r.motionChanges = r.lightChanges = r.resets = 0;
        r.fineChanges = r.fineFrames = 0;
        r.cameraBudget = {};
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
    lastTimings.sampling = sample.sampling;
    lastTimings.domains = sample.domains;
    lastTimings.pathPolicy = sample.pathPolicy;
    lastTimings.independent = sample.cameraRays;
    lastTimings.cameraBudgetMs = sample.cameraRays ? UINT(sample.budget) : 0u;
    lastTimings.cameraLevel = (sample.hybrid>>HybridPressureShift)&HybridPressureMask;
    lastTimings.worldCacheBytes = sample.worldCacheBytes;
    lastTimings.census = sample.census;
    lastTimings.events = {};
    lastTimings.samplingEvents = {};
    lastTimings.shadows = {};
    lastTimings.detailMs = {};
    lastTimings.splitMask=sample.splitMask;
    lastTimings.batches=sample.batches;
    lastTimings.filmQueue=(sample.hybrid & HybridInfo::Film)!=0u;
    lastTimings.capacityWidth=texWidth;
    lastTimings.capacityHeight=texHeight;
    lastTimings.dormant=sample.dormant;
    lastTimings.changedKeys=sample.changedKeys;
    lastTimings.rebuilt=sample.rebuilt;
    lastTimings.deferred=sample.deferred;
    lastTimings.lateSun=sample.lateSun;
    lastTimings.rotatedSun=sample.rotatedSun;
    lastTimings.filmSlots=sample.filmSlots;
    lastTimings.measuredMask=sample.measureThreads ? sample.splitMask : 0u;
    lastTimings.invocations={};
    for (UINT j=0;j<SplitTicks;++j) if (lastTimings.measuredMask&(1u<<j))
    {
        D3D12_QUERY_DATA_PIPELINE_STATISTICS stats{};
        std::memcpy(&stats,counters+(InvocationReadback+j*sizeof(stats))/sizeof(UINT),sizeof(stats));
        lastTimings.invocations[j]=stats.CSInvocations;
    }
    if (sample.census)
    {
        for (UINT j=0;j<2*SunCache::Count;++j) if (sample.sunMask&(1u<<j))
        {
            uint64_t span[2]{};
            std::memcpy(span,counters+LampReadback/4+4*(j+2),sizeof(span));
            if (span[1]>span[0]) lastTimings.detailMs[j]=double(span[1]-span[0])*1000./timestampFreq;
        }
        // The optics interval also includes the layer barrier when no
        // optical surfaces are present. Keep the parent timing inclusive.
        constexpr UINT finalDetail = 2*SunCache::Count + (ProbeTicks-1);
        constexpr UINT splitDetail = finalDetail + FinalTicks;
        static_assert(FinalTicks==2);
        static_assert(RasterTimings::DetailCount==splitDetail+SplitTicks);
        uint64_t boundaries[FinalTicks]{};
        std::memcpy(boundaries,counters+FinalReadback/sizeof(UINT),sizeof(boundaries));
        if (ticks[18]<=boundaries[0] && boundaries[0]<=boundaries[1] && boundaries[1]<=ticks[19])
        {
            lastTimings.detailMs[finalDetail]=double(boundaries[0]-ticks[18])*1000./timestampFreq;
            lastTimings.detailMs[finalDetail+1]=double(boundaries[1]-boundaries[0])*1000./timestampFreq;
            r.secondary.opticsSetupMs += lastTimings.detailMs[finalDetail];
            r.secondary.compositeRasterMs += lastTimings.detailMs[finalDetail+1];
            r.secondary.finalTailMs += double(ticks[19]-boundaries[1])*1000./timestampFreq;
            ++r.secondary.finalSamples;
        }
        // Solar traversal is the tail of direct. The other traces are
        // prefixes of their parents. Never add nested times to the total.
        constexpr UINT begin[]={8,12,17,10,11};
        static_assert(std::size(begin)==SplitTicks);
        for (UINT j=0;j<SplitTicks;++j) if (sample.batches == 1 && (sample.splitMask&(1u<<j)))
        {
            uint64_t stamp=0;
            std::memcpy(&stamp,counters+SplitReadback/4+2*j,sizeof(stamp));
            const UINT i=begin[j];
            if (stamp>=ticks[i] && stamp<=ticks[i+1])
                lastTimings.detailMs[splitDetail+j]=double(j?stamp-ticks[i]:ticks[i+1]-stamp)*1000./timestampFreq;
        }
        if (sample.probeTicksPerMs>0.)
        {
            uint64_t span[ProbeTicks]{};
            std::memcpy(span,counters+ProbeReadback/4,sizeof(span));
            for (UINT j=0;j+1<ProbeTicks;++j) if (span[j+1]>span[j])
                lastTimings.detailMs[2*SunCache::Count+j]=double(span[j+1]-span[j])/sample.probeTicksPerMs;
        }
    }
    for (UINT i=0; i<RasterTicks-1; ++i)
    {
        lastTimings.ms[i] = double(ticks[i+1]-ticks[i])*1000.0/double(timestampFreq);
        r.elapsed[i] += lastTimings.ms[i];
    }
    std::array<double,ComputeTicks-1> asyncMs{};
    bool measuredAsync = false;
    if (sample.computeTicksPerMs > 0)
    {
        uint64_t times[ComputeTicks];
        std::memcpy(times,counters+16+2*RasterTicks,sizeof(times));
        if (std::is_sorted(times,times+ComputeTicks))
        {
            for (UINT i=0;i<ComputeTicks-1;++i)
            {
                asyncMs[i] = double(times[i+1]-times[i])/sample.computeTicksPerMs;
                r.computeMs[i] += asyncMs[i];
            }
            measuredAsync = true;
            ++r.computeFrames;
        }
    }
    // Dynamic resolution may adjust the time allowance every few frames.
    // Normalize each sample against its own submitted target.
    const bool adaptive = sample.budget > 0 && (mode == 22u || (sample.cameraRays && mode == 21u)) &&
        !(sample.options & Protocol::RasterDisable::Adaptive);
    if (adaptive)
    {
        const double ratio = double(ticks[RasterTicks-1]-ticks[0])*1000.0/(double(timestampFreq)*sample.budget);
        if (sample.cameraRays)
        {
            r.cameraBudget.Observe(ratio);
            r.pressure = r.cameraBudget.Pressure();
        }
        else
        {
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
    }
    if (sample.cameraRays)
    {
        const auto* events = counters + FrameCounterReadback/sizeof(UINT);
        auto& t = r.secondary;
        std::copy_n(events,FrameCounterWords,lastTimings.events.begin());
        std::copy_n(events+SamplingStart,RasterTimings::SamplingCount,lastTimings.samplingEvents.begin());
        if (sample.census && !(sample.frame%60u) && (sample.hybrid & HybridInfo::Maps))
            r.shadows.sun.Observe(events+SamplingStart+10u,sample.epoch,mode);
        if (!r.measurements) t.firstFrame = sample.frame;
        t.gpu[r.measurements] = double(ticks[RasterTicks-1]-ticks[0])*1000.0/double(timestampFreq);
        if (scene.DetailEnabled()) scene.DetailTiming(float(t.gpu[r.measurements]),sample.budget);
        for (size_t i=0;i<RasterTimings::Count;++i)
            t.stage[i][r.measurements] = lastTimings.ms[i];
        if (sample.census) t.sampledGpu += t.gpu[r.measurements];
        else t.regularGpu += t.gpu[r.measurements];
        if (t.gpu[r.measurements] > t.peak)
        {
            t.peak = t.gpu[r.measurements];
            t.peakFrame = sample.frame;
            std::copy_n(lastTimings.ms.data(),RasterTicks-1,t.worst);
        }
        if (sample.census)
        {
            const auto& sources=r.sources[slot];
            if (sources.lamps.size()==sample.lights)
            {
                lastTimings.shadows.valid=true;
                auto& demand=r.demand;
                // Profiling must not accelerate adaptation.
                const bool feedback=sample.frame%60u==0u;
                if (feedback)
                {
                    demand.previous.clear();
                    demand.mode=mode;
                    demand.epoch=sample.epoch;
                    demand.frame=sample.frame;
                }
                UINT empty=0,unvisited=0,unlit=0,windows=0,usedWindows=0;
                for (UINT i=0;i<sample.lights;++i)
                {
                    const auto& lamp=sources.lamps[i];
                    const auto* row=events+FrameCounterWords+SourceWords*i;
                    bool refresh=false, complete=true;
                    double refreshMs=0;
                    for (unsigned j=0;j<2;++j)
                        if (sources.selected[j]==i+1 && (sources.refresh&(1u<<j)))
                        {
                            refresh=true;
                            uint64_t stamp[2]{};
                            std::memcpy(stamp,counters+LampReadback/4+4*j,sizeof(stamp));
                            if (stamp[1]>stamp[0]) refreshMs+=double(stamp[1]-stamp[0])*1000./timestampFreq;
                            else complete=false;
                        }
                    lastTimings.shadows.Add(lamp.Flags,row,refresh,complete ? refreshMs : 0.0);
                    empty+=!sources.reachable[i];
                    unvisited+=!row[0] && !row[1];
                    unlit+=!row[7];
                    if (lamp.Flags&Protocol::LightFlags::Window) { ++windows; usedWindows+=row[7]!=0; }
                    if (feedback && (sample.hybrid&HybridInfo::Maps) && (lamp.Flags&(Protocol::LightFlags::Lamp|Protocol::LightFlags::OccludeFill)))
                        demand.previous.push_back({lamp,LightDemand::Score(row[4],row[5],refresh,float(refreshMs)),row[4]+row[5]});
                    const auto binding=sources.bindings[i];
                    const UINT resolution=binding ? LampShadowCache::Address((binding&127u)-1u,0).size : 0u;
                    if (sample.profile && (feedback || refresh))
                        log("DX12 light_frame=%u epoch=%u mode=%u id=%u flags=%u x=%.3f y=%.3f z=%.3f radius=%.3f receiver=%u primary=%u secondary=%u range=%u qualified=%u mapped=%u queries=%u blocked=%u lit=%u refreshed=%u refresh_ms=%.6f face_size=%u overlay=%u moving_faces=%u",
                            sample.frame,sample.epoch,mode,i,lamp.Flags,lamp.Position[0],lamp.Position[1],lamp.Position[2],
                            1.f/lamp.InverseRadius,unsigned(sources.reachable[i]),row[0],row[1],row[2],row[3],row[4],row[5],row[6],row[7],unsigned(refresh),refreshMs,resolution,
                            (binding>>7)&15u,unsigned(std::popcount(binding>>11)));
                }
                auto& fields=lastTimings.events;
                fields[106]=sources.farGuides;
                fields[107]=sources.signGuides;
                fields[108]=sources.windows;
                fields[109]=empty;
                fields[110]=sources.geometry;
                fields[111]=sources.motion;
                if (!(sample.frame%60u))
                    log("DX12 light census frame %u: %u lights, %u empty bounds, %u unvisited, %u without lit samples, window fills %u of %u lit",
                        sample.frame,sample.lights,empty,unvisited,unlit,usedWindows,windows);
            }
            t.lastCensus = sample.frame;
            ++t.sampled;
            for (UINT i=0;i<FrameCounterWords;++i) t.events[i] += lastTimings.events[i];
        }
        const UINT values[] = {sample.lights,sample.placed,sample.billboards,counters[8],counters[0],counters[10],
            counters[11],counters[5],counters[6],counters[7],counters[12],counters[13]};
        for (size_t i=0;i<std::size(values);++i) t.totals[i] += values[i];
        if (sample.giMode & RasterWorldCache)
        {
            r.secondary.worldHits += events[0];
            ++r.secondary.worldFrames;
        }
        r.secondary.queued += (sample.giMode & RasterTileQueue) != 0;
        r.secondary.cloudFrames += (sample.giMode & RasterClouds) != 0;
        r.secondary.nrdFrames += (sample.giMode & RasterNrd) != 0;
        r.secondary.compactFrames += (sample.giMode & RasterCompact) != 0;
        r.secondary.directFrames += (sample.giMode & RasterDirectHistory) != 0;
        r.secondary.lutFrames += (sample.giMode & RasterClouds) && ((sample.giMode & RasterResetSky) || !(sample.frame & 3u));
        const auto* counts = counters + RasterCountsOffset/sizeof(UINT);
        if (sample.profile)
        {
            // Build one line and flush once. Use the fenced frame index,
            // including for the scene counts and queue lengths.
            std::string line;
            line.reserve(6400);
            {
                static constexpr const char* groups[]={"architecture","prop","rigid","skinned","other"};
                static constexpr const char* metrics[]={"_input","_frustum","_hiz","_draw","_triangles"};
                for (unsigned g=0;g<std::size(groups);++g)
                {
                    line+=" "+std::string(groups[g])+"_hits="+std::to_string(events[GroupStart+5*GroupWords+g]);
                    if (counters[8])
                        for (unsigned m=0;m<GroupWords;++m)
                            line+=" "+std::string(groups[g])+metrics[m]+"="+std::to_string(events[GroupStart+g*GroupWords+m]);
                }
            }
            line += " gpu_ms="+std::to_string(t.gpu[r.measurements]);
            line += " lamp_maps="+std::to_string(sample.lampMaps);
            line += " lamp_refreshes="+std::to_string(sample.refreshed);
            line += " lamp_256="+std::to_string(sample.lampNear)+" lamp_128="+std::to_string(sample.lampMedium)+
                " lamp_64="+std::to_string(sample.lampFar)+" lamp_overlays="+std::to_string(sample.overlays)+
                " lamp_static_faces="+std::to_string(sample.staticFaces)+" lamp_moving_faces="+std::to_string(sample.movingFaces)+
                " lamp_fallback_faces="+std::to_string(sample.fallbackFaces);
            line += " sun_mask="+std::to_string(sample.sunMask);
            line += " sun_late="+std::to_string(sample.lateSun)+" sun_rotated="+std::to_string(sample.rotatedSun);
            line += " film_slots="+std::to_string(sample.filmSlots);
            line += " world_cache_bytes="+std::to_string(sample.worldCacheBytes);
            line += " sun_changed_keys="+std::to_string(sample.changedKeys)+" sun_rebuilt="+
                std::to_string(sample.rebuilt)+" sun_deferred_mask="+std::to_string(sample.deferred);
            line += " sun_dormant="+std::to_string(sample.dormant)+" split_mask="+std::to_string(sample.splitMask);
            for (UINT j=0;j<SplitTicks;++j) if (lastTimings.measuredMask&(1u<<j))
                line+=" "+std::string(RasterTimings::InvocationNames[j])+"="+std::to_string(lastTimings.invocations[j]);
            for (UINT j=0;j<SunCache::Count;++j)
                line+=" sun_c"+std::to_string(j)+"_pixels="+std::to_string(sample.sunPixels[j]);
            for (size_t j=0;j<RasterTimings::DetailCount-(sample.batches>1 ? SplitTicks : 0u);++j)
                line+=" "+std::string(RasterTimings::DetailNames[j])+"="+std::to_string(lastTimings.detailMs[j]);
            line += " sampling="+std::to_string(sample.sampling)+" sampling_domains="+std::to_string(sample.domains);
            line += " path_depth="+std::to_string(sample.pathPolicy.depth)+" rr_second="+std::to_string(sample.pathPolicy.second)+
                " rr_third="+std::to_string(sample.pathPolicy.third)+" study="+std::to_string(sample.pathPolicy.study);
            for (size_t i=0;i<RasterTimings::SamplingCount;++i)
                line+=" "+std::string(RasterTimings::SamplingNames[i])+"="+std::to_string(lastTimings.samplingEvents[i]);
            line += " hit_batches="+std::to_string(sample.batches)+" capacity_width="+std::to_string(texWidth)+
                " capacity_height="+std::to_string(texHeight);
            line += " film_queue="+std::to_string((sample.hybrid & HybridInfo::Film) != 0u);
            if (lastTimings.shadows.valid)
                for (size_t g=0;g<std::size(ShadowWork::Groups);++g)
                    for (size_t j=0;j<std::size(ShadowWork::Fields);++j)
                        line+=" "+std::string(ShadowWork::Groups[g])+"_"+ShadowWork::Fields[j]+"="+
                            std::to_string(lastTimings.shadows.values[g][j]);
            line += " camera_budget_ms="+std::to_string(lastTimings.cameraBudgetMs);
            line += " camera_level="+std::to_string(lastTimings.cameraLevel);
            line += " diffuse_pressure="+std::to_string(float((sample.hybrid>>HybridPressureShift)&HybridPressureMask)*0.125f);
            if (measuredAsync)
            {
                line += " async_grid_ms="+std::to_string(asyncMs[0]);
                line += " async_probes_ms="+std::to_string(asyncMs[1]);
                line += " async_sky_ms="+std::to_string(asyncMs[2]);
                line += " async_fog_ms="+std::to_string(asyncMs[3]);
            }
            for (size_t i=0;i<RasterTimings::Count;++i)
                line += std::string(" ")+RasterTimings::Names[i]+"_ms="+std::to_string(lastTimings.ms[i]);
            for (size_t i=0;i<FrameCounterWords;++i)
                line += std::string(" ")+RasterTimings::EventNames[i]+"="+std::to_string(lastTimings.events[i]);
            log("DX12 frame=%u mode=%u epoch=%u width=%u height=%u gi=%u disable=%u perf=%u lights=%u placed=%u billboards=%u packets=%u first=%u late=%u hiz=%u solid=%u water_pixels=%u alpha_retraces=%u held=%u traced=%u second_jobs=%u third_jobs=%u water_jobs=%u film_rays=%u%s",
                sample.frame,mode,sample.epoch,sample.width,sample.height,sample.giMode,sample.options,sample.perf,
                sample.lights,sample.placed,sample.billboards,counters[8],counters[0],counters[10],counters[11],counters[5],counters[6],counters[7],
                counters[14],counters[15],(sample.giMode & RasterWavefront)?counts[0]:0u,(sample.giMode & RasterWavefront)?counts[1]:0u,
                counts[2],counts[4],line.c_str());
        }
        r.secondary.waterJobs += counts[2];
        r.secondary.coveredFrames += counts[3] == 1u;
        r.secondary.submergedFrames += counts[3] == 2u;
        r.secondary.filmRays += counts[4];
        r.secondary.filmFallback += counts[5];
        r.secondary.filmCamera += counts[6];
        r.secondary.filmEnvironment += counts[7];
        r.secondary.hemisphereFrames += sample.hemisphere;
        r.secondary.mapFrames += (sample.hybrid & HybridMaps) != 0;
        r.secondary.filmQueueFrames += (sample.hybrid & HybridFilm) != 0;
        r.secondary.giFrames += (sample.hybrid & HybridGI) != 0;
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
        r.secondary.rays += events[1];
        r.secondary.terminals += events[3];
        r.secondary.cached += events[2];
    }
    if (++r.measurements < 60) return;
    double total = 0;
    for (auto& ms : r.elapsed) { ms /= r.measurements; total += ms; }
    const double first = r.elapsed[10]+r.elapsed[11];
    log("DX12 GPU mode %u %ux%u disable %u perf %u (60 samples): visibility %.3f, grid/material %.3f, clouds/bins/join/fog/probes %.3f, direct %.3f, bounce %.3f, water %.3f, composite %.3f, filter %.3f, total %.3f ms, pressure %.2f, target %.2f ms",
        mode,sample.width,sample.height,sample.options,sample.perf,r.elapsed[0]+r.elapsed[1],r.elapsed[2],r.elapsed[3]+r.elapsed[4]+r.elapsed[5]+r.elapsed[6]+r.elapsed[7],
        r.elapsed[8],r.elapsed[9]+first+r.elapsed[12]+r.elapsed[13],r.elapsed[14],r.elapsed[15]+r.elapsed[17]+r.elapsed[18],r.elapsed[16],total,r.pressure,sample.budget);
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
    if (r.fineFrames)
        log("DX12 diffuse invalidation: %.1f/4096 tiles per aligned frame (%.2f%% over %u frames)",
            double(r.fineChanges)/r.fineFrames,100.0*r.fineChanges/(4096.0*r.fineFrames),r.fineFrames);
    r.fineChanges = r.fineFrames = 0;
    if (sample.cameraRays)
    {
        auto& t = r.secondary;
        std::sort(std::begin(t.gpu),std::end(t.gpu));
        log("DX12 frame window %u..%u mode %u epoch %u GI 0x%08x: GPU min %.3f, p50 %.3f, p95 %.3f, max %.3f ms at %u",
            t.firstFrame,sample.frame,mode,sample.epoch,sample.giMode,t.gpu[0],(t.gpu[29]+t.gpu[30])*0.5,t.gpu[56],t.gpu[59],t.peakFrame);
        std::string stages;
        for (size_t i=0;i<RasterTimings::Count;++i)
        {
            auto& stage = t.stage[i];
            std::sort(std::begin(stage),std::end(stage));
            stages += std::string(" ")+RasterTimings::Names[i]+"="+std::to_string((stage[29]+stage[30])*0.5)+
                "/"+std::to_string(stage[56])+"/"+std::to_string(stage[59]);
        }
        log("DX12 pass p50/p95/max ms:%s",stages.c_str());
        if (t.finalSamples)
            log("DX12 final/post breakdown (%u census frames) ms: optics/setup %.3f, composite raster %.3f, transitions/post %.3f",
                t.finalSamples,t.opticsSetupMs/t.finalSamples,t.compositeRasterMs/t.finalSamples,t.finalTailMs/t.finalSamples);
        if (t.sampled && t.sampled<r.measurements)
            log("DX12 GPU mean ms by instrumentation: regular %.3f (%u), census %.3f (%u)",
                t.regularGpu/(r.measurements-t.sampled),r.measurements-t.sampled,t.sampledGpu/t.sampled,t.sampled);
        const auto* w = t.worst;
        log("DX12 slowest frame %u (ms): maps %.3f, visibility %.3f, grid/material %.3f, clouds %.3f, bins %.3f, join %.3f, fog %.3f, probes %.3f, direct %.3f, classify %.3f, diffuse/unified %.3f, glossy %.3f, second %.3f, third %.3f, water %.3f, accumulate %.3f, filter %.3f, film %.3f, final %.3f",
            t.peakFrame,w[0],w[1],w[2],w[3],w[4],w[5],w[6],w[7],w[8],w[9],w[10],w[11],w[12],w[13],w[14],w[15],w[16],w[17],w[18]);
        auto avg = [&](unsigned i){ return double(t.totals[i])/r.measurements; };
        log("DX12 scene/frame: lights %.1f, instances %.0f, billboards %.0f, packets %.0f, first %.0f, late %.0f, Hi-Z %.0f, solid %.0f, water %.0f, alpha retraces %.0f, GI reused %.0f, shortened %.0f",
            avg(0),avg(1),avg(2),avg(3),avg(4),avg(5),avg(6),avg(7),avg(8),avg(9),avg(10),avg(11));
        if (t.sampled)
        {
            auto e = [&](unsigned i){ return double(t.events[i])/t.sampled; };
            log("DX12 census %u frames ending %u, events/sample: world hits %.0f, rays %.0f, screen hits %.0f, endpoints %.0f",
                t.sampled,t.lastCensus,e(0),e(1),e(2),e(3));
            log("DX12 materials: vehicle %.0f, skin %.0f, foliage %.0f, other moving %.0f, metal/coat %.0f, broad %.0f, plain %.0f, other %.0f",
                e(4),e(5),e(6),e(7),e(8),e(9),e(10),e(11));
            log("DX12 screen rejects: moving/key %.0f, outside %.0f, face/flags %.0f, depth %.0f, angle %.0f, material %.0f, emitter %.0f, no continuation %.0f",
                e(12),e(13),e(14),e(15),e(16),e(17),e(18),e(19));
            log("DX12 irradiance: material/view denied %.0f, footprint denied %.0f, eligible %.0f, terminated %.0f, cold %.0f, interpolated %.0f, refreshed %.0f, reused %.0f, missed %.0f, slot occupied %.0f, emitter fallback %.0f, matte %.0f, full %.0f",
                e(20),e(21),e(22),e(23),e(24),e(25),e(26),e(27),e(28),e(57),e(29),e(30),e(31));
            log("DX12 primary: candidates %.0f, contributing non-fill %.0f, in-range fills %.0f, reservoir %.0f, sun mapped %.0f, sun fallback %.0f, zero fills %.0f, lamp mapped %.0f, lamp fallback %.0f, blocker reuse %.0f, probes 4/8 taps %.0f/%.0f",
                e(32),e(33),e(34),e(35),e(36),e(37),e(38),e(41),e(42),e(43),e(46),e(47));
            log("DX12 local: fill mapped %.0f, fill fallback %.0f, secondary candidates full/matte %.0f/%.0f, weighted fills %.0f, selected %.0f, grid blockers %.0f, shared shadow queries %.0f",
                e(39),e(40),e(44),e(45),e(48),e(49),e(62),e(63));
            log("DX12 query paths: sun %.0f, primary local %.0f, diffuse %.0f, glossy %.0f, fill %.0f, window fills in range %.0f positive %.0f",
                e(96),e(97),e(98),e(99),e(100),e(101),e(102));
            log("DX12 paths: glossy %.0f, diffuse %.0f, water %.0f, miss %.0f, moving hit %.0f, static hit %.0f, film reused %.0f, NRD holes diffuse/spec %.0f/%.0f, invalid diffuse/spec %.0f/%.0f",
                e(50),e(51),e(52),e(53),e(54),e(55),e(56),e(58),e(59),e(60),e(61));
            log("DX12 direct: sun contact %.0f blocked %.0f SIGMA %.0f, non-fill emergency %.0f fixed %.0f spot %.0f window %.0f vehicle %.0f, fill shadowed %.0f wrapped %.0f outdoor %.0f, shadow ranks %.0f/%.0f/%.0f/%.0f, pane tests %.0f",
                e(64),e(65),e(66),e(67),e(68),e(69),e(70),e(71),e(72),e(73),e(74),e(75),e(76),e(77),e(78),e(79));
            log("DX12 world table: probes %.0f, rejected key %.0f tag %.0f age %.0f invalid %.0f, refresh scheduled %.0f age %.0f, written %.0f",
                e(80),e(81),e(82),e(83),e(84),e(85),e(86),e(87));
            log("DX12 layers: cutouts %.0f visible %.0f, decals %.0f applied %.0f native colour %.0f, effects %.0f, NRD repaired diffuse/spec %.0f/%.0f",
                e(88),e(89),e(90),e(91),e(92),e(93),e(94),e(95));
        }
        log("DX12 Hybrid: maps %u/60, lamp maps %u (%u update jobs), film queue %u/60, material GI %u/60, mode %u",
            t.mapFrames,t.lampMaps,t.refreshed,t.filmQueueFrames,t.giFrames,mode);
        log("DX12 film mode %u (per frame): %.0f rays, sky camera %.0f, hemisphere %.0f, fallback %.0f, hemisphere bound %u/60, film queue %u/60",
            mode,double(t.filmRays)/r.measurements,double(t.filmCamera)/r.measurements,
            double(t.filmEnvironment)/r.measurements,double(t.filmFallback)/r.measurements,UINT(t.hemisphereFrames),UINT(t.filmQueueFrames));
        log("DX12 bounce mode %u disable %u (per frame): held %.0f, traced %.0f, rays %.0f, diffuse endpoints %.0f, screen cached %.0f (%.1f%%), queued %u/60, world hits %.0f (%u/60 enabled), clouds %u/60, NRD %u/60, compact %u/60, wavefront %u/60, second %.0f, third %.0f, DI %u/60, sky LUT %u/60",
            mode,sample.options,double(t.held)/r.measurements,double(t.traced)/r.measurements,
            double(t.rays)/r.measurements,double(t.terminals)/r.measurements,double(t.cached)/r.measurements,
            t.terminals ? 100.0*double(t.cached)/double(t.terminals) : 0.0,UINT(t.queued),
            double(t.worldHits)/r.measurements,UINT(t.worldFrames),UINT(t.cloudFrames),UINT(t.nrdFrames),UINT(t.compactFrames),
            UINT(t.waveFrames),double(t.second)/r.measurements,double(t.third)/r.measurements,UINT(t.directFrames),UINT(t.lutFrames));
        r.secondary = {};
    }
    if (adaptive && !sample.cameraRays)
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

// Only query allocations on a route change. These subtotals describe
// committed resources for the named groups, excluding driver residency,
// the TLAS, scene assets and retired frame slots.
void ReportCameraStorage(const CameraRoute& route, UINT batches, UINT desiredFilm, LogFunction log)
{
    auto& r = raster;
    auto mib = [&](const ComPtr<ID3D12Resource>& resource) -> double
    {
        if (!resource) return 0.;
        auto desc = resource->GetDesc();
        return double(device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes)/1048576.;
    };
    const double guides = mib(r.gbuffer)+mib(r.motion)+mib(r.deviceDepth)+mib(r.visibility)+mib(r.depth)+
        mib(r.diffuseAlbedo)+mib(r.specularAlbedo)+mib(r.normalRoughness)+mib(r.diagnostic);
    const double gi = mib(r.guide)+mib(r.oldGuide)+mib(giReservoirs)+mib(oldGiReservoirs);
    const double horizon = mib(r.farTarget)+mib(r.farDepth);
    const double signals = mib(r.history[0])+mib(r.history[1])+mib(r.specHistory[0])+mib(r.specHistory[1])+
        mib(r.moments[0])+mib(r.moments[1])+mib(r.filterScratch)+mib(r.directHistory[0])+mib(r.directHistory[1]);
    const double jobs = mib(r.pathStates)+mib(r.continuations)+mib(r.endpoints)+mib(r.waterJobs)+mib(r.waterArgs)+
        mib(r.split.solarArgs)+mib(r.dispatchArgs[0])+mib(r.dispatchArgs[1])+mib(r.dispatchArgs[2]);
    log("DX12 camera mode %u active %ux%u capacity %ux%u sampling %u route %u split %u failed_passes %u "
        "batches %u film_queue %u film_slots %u/%u MiB guides %.2f signals %.2f jobs %.2f hits %.2f layers %.2f "
        "world %.2f GI %.2f horizon %.2f NRD %.2f",
        route.mode,route.width,route.height,texWidth,texHeight,route.sampling,route.features,route.splitMask,r.split.failedPasses,
        batches,route.filmList,route.filmSlots,desiredFilm,guides,signals,jobs,mib(r.split.hits),mib(layerHistory),
        mib(r.worldCache),gi,horizon,nrd.TextureStorage(mib));
}

// One shared allocation bounds the additional scratch at 192 MiB. Keep
// the original single-dispatch shaders for reference, comparison and OOM.
bool PrepareSplit(const DxrScene::Scene& scene,UINT mode,bool cameraRays,bool compact,LogFunction log)
{
    auto& r=raster;
    auto& split=r.split;
    split.mask=0;
    namespace S=Protocol::CameraSampling;
    const UINT sampling=scene.Frame()->Sampling;
    if (!cameraRays || !indirect || split.failed || (sampling&S::Reference) ||
        !HitQueueLayout::BatchSize(activeWidth,activeHeight)) return true;
    const bool sun=!(sampling&S::InlineSun);
    const bool second=mode==22u && compact && !(sampling&S::InlineSecond) &&
        !(scene.RasterDisabled() & Protocol::RasterDisable::BounceQueue);
    const bool film=r.waterArgs && r.waterJobs && r.pathStates && !r.filmScratchFailed && !(sampling&S::InlineFilm) &&
        !(scene.RasterDisabled() & Protocol::RasterDisable::HybridFilm);
    const bool first=compact && (scene.RasterDisabled() & Protocol::RasterExperiment::FastDiffuse) &&
        !(sampling&S::InlineFirst);
    if (!sun && !second && !film && !first) return true;
    try
    {
        static_assert(Protocol::MaxInstances<=0x1000000u);
        if (!split.hits)
        {
            // Active dimensions can have a different alignment from the
            // output capacity. Leave room for any legal batch at this size.
            const uint64_t bytes = (std::min<uint64_t>)(uint64_t(texWidth)*texHeight,HitQueueLayout::Limit)*HitPacketBytes;
            split.hits=MakeBuffer(UINT(bytes));
            log("DX12 shared hit queue %.1f MiB",double(bytes)/1048576.);
        }
        auto preparePass = [&](UINT bits, auto prepare)
        {
            if (split.failedPasses & bits) return true;
            try
            {
                if (!prepare()) return false;
                split.mask |= bits;
            }
            catch (const std::exception& e)
            {
                split.failedPasses |= bits;
                log("DX12 split pass mask %u unavailable, using inline: %s",bits,e.what());
            }
            return true;
        };
        if (sun && !preparePass(1u,[&] {
            if (!split.solarArgs) split.solarArgs=MakeBuffer(MaxHitBatches*sizeof(D3D12_DISPATCH_ARGUMENTS));
            const bool ready=mode==22u ? Pipeline(split.shadePt,log,"ShadePtSun",DxrShadePtSunShader) :
                Pipeline(split.shade,log,"ShadeQueuedSun",DxrShadeQueuedSunShader);
            return ready && Pipeline(split.solar,log,"TraceSolarQueue",DxrTraceSolarQueueShader);
        })) return false;
        if (second && !preparePass(2u,[&] {
            return Pipeline(split.intersectSecond,log,"IntersectSecond",DxrIntersectSecondShader) &&
                Pipeline(split.shadeSecond,log,"ShadeSecond",DxrShadeSecondShader);
        })) return false;
        if (film && !preparePass(4u,[&] {
            return Pipeline(split.intersectFilm,log,"IntersectRasterFilm",DxrIntersectRasterFilmShader) &&
                Pipeline(split.shadeFilm,log,"ResolveRasterFilm",DxrResolveRasterFilmShader);
        })) return false;
        if (first && !preparePass(24u,[&] {
            if (!r.pathStates)
            {
                const uint64_t bytes = uint64_t(texWidth)*texHeight*PathStateBytes;
                if (bytes > 384ull*1024*1024) throw std::runtime_error("oversized glossy state");
                r.pathStates = MakeBuffer(UINT(bytes));
            }
            return Pipeline(split.intersectDiffuse,log,"IntersectFirstDiffuse",DxrIntersectFirstDiffuseShader) &&
                Pipeline(split.shadeDiffuse,log,"ShadeFirstDiffuse",DxrShadeFirstDiffuseShader) &&
                Pipeline(split.intersectGlossy,log,"IntersectFirstGlossy",DxrIntersectFirstGlossyShader) &&
                Pipeline(split.shadeGlossy,log,"ShadeFirstGlossy",DxrShadeFirstGlossyShader);
        })) return false;
    }
    catch (const std::exception& e)
    {
        split.failed=true;
        log("DX12 split passes unavailable, retaining inline shading: %s",e.what());
    }
    return true;
}

bool PrepareRaster(const DxrScene::Scene& scene, UINT mode, bool cameraRays, bool rasterPrimary, bool hasWater, LogFunction log)
{
    auto& r = raster;
    if (r.failed) return false;
    try
    {
        if (!Pipeline(r.unpack,log,"ResolveVisibility",DxrResolveVisibilityShader)) return false;
        if (mode >= 21u && (!Pipeline(r.accumulate,log,"AccumulateRaster",DxrAccumulateRasterShader) ||
                            !Pipeline(r.optics,log,"ResolveRasterOptics",DxrResolveRasterOpticsShader) ||
                            !Pipeline(r.composite,log,"CompositeRaster",DxrCompositeRasterShader))) return false;
        const auto options = scene.RasterDisabled();
        const bool filmList = cameraRays && indirect && !(options & Protocol::RasterDisable::HybridFilm) &&
            !(scene.Frame()->Sampling & Protocol::CameraSampling::Reference) && !r.filmScratchFailed;
        if (mode >= 21u && (hasWater || filmList))
        {
            if (hasWater && !Pipeline(r.shadeWater,log,"ShadeRasterWater",DxrShadeRasterWaterShader)) return false;
            // Water and film have disjoint lifetimes. A dry recording must
            // get the same film queue as one loaded after a water scene.
            try
            {
                const uint64_t count = uint64_t(texWidth)*texHeight;
                if (count > UINT_MAX/RasterSurfaceStride) throw std::runtime_error("oversized surface queue");
                if (!r.waterJobs) r.waterJobs = MakeBuffer(UINT(count*4));
                if (!r.waterArgs) r.waterArgs = MakeBuffer(HitQueueLayout::ArgsBytes);
                if (cameraRays && !r.pathStates && (hasWater || !(scene.Frame()->Sampling & Protocol::CameraSampling::InlineFilm)))
                    r.pathStates = MakeBuffer(UINT(count*PathStateBytes));
            }
            catch (const std::exception& e)
            {
                if (hasWater) throw;
                r.filmScratchFailed = true;
                log("DX12 film list unavailable, using full screen: %s",e.what());
            }
        }
        const bool compact = mode >= 21u && indirect && (options & Protocol::RasterExperiment::CompactedBounce) &&
            !(options & Protocol::RasterExperiment::ForceQueue);
        if (!PrepareSplit(scene,mode,cameraRays,compact,log)) return false;
        if (!(r.split.mask&1u) && !Pipeline(r.shade,log,"ShadeRaster",DxrShadeRasterShader)) return false;
        if (cameraRays && !(r.split.mask&4u) && !Pipeline(r.film,log,"ShadeRasterFilm",DxrShadeRasterFilmShader)) return false;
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
                !(options & Protocol::RasterExperiment::NoNrd) && !(pathPolicy.study & StudyFallback) &&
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
                // No descriptors have been published on this first attempt.
                // Discard the whole resource group, including a partial RTV.
                r.farTarget.Reset();
                r.farDepth.Reset();
                r.farRtv.Reset();
                r.farDsv.Reset();
                r.farGraphics.Reset();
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
        if (cameraRays && cameraDiagnostic && !r.diagnostic)
            r.diagnostic = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (r.exportGuides && !r.diffuseAlbedo)
        {
            r.diffuseAlbedo = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
            r.specularAlbedo = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
            r.normalRoughness = CreateUavTexture(texWidth,texHeight,DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        if (cameraRays && (scene.RasterDisabled() & Protocol::RasterExperiment::WorldCache) &&
            !r.worldCache && !r.worldFailed)
        {
            try
            {
                const UINT bytes = WorldCacheBytes + ((pathPolicy.study & StudyStorage) ? StudyBytes : 0u);
                r.worldCache = MakeBuffer(bytes);
                r.worldBytes = bytes;
            }
            catch (const std::exception& ex)
            {
                r.worldFailed = true;
                log("DX12 world cache unavailable, using direct evaluation: %s",ex.what());
            }
        }
        // Retain both variants when the host changes the light transport mask.
        r.fastDiffuse = cameraRays && (options & Protocol::RasterExperiment::FastDiffuse);
        // Keep readiness separate so an A/B switch cannot bind an
        // uncompiled inline pipeline after warming up split transport.
        const bool splitFirst=(r.split.mask&8u)!=0u;
        auto& diffuse = splitFirst ? r.queuedFirst : r.diffuse[r.fastDiffuse];
        // Wait for the selected shaders before compiling a fallback. An existing
        // unified pipeline can still render during a live switch to compact queues.
        if (compact && !diffuse.compactReady && !r.compactFailed)
        {
            try
            {
                if (Pipeline(r.classifyBounce,log,"ClassifyRasterBounce",DxrClassifyRasterBounceShader) &&
                    (splitFirst || (PrepareRasterDiffuse(false,log) &&
                        Pipeline(r.glossyBounce,log,"GlossyRasterBounce",DxrGlossyRasterBounceShader))))
                {
                    if (!r.endpoints)
                    {
                        const uint64_t bytes = uint64_t(texWidth)*texHeight*4;
                        if (bytes > 160ull*1024*1024) throw std::runtime_error("endpoint buffer above 160 MiB");
                        r.endpoints = MakeBuffer(UINT(bytes));
                    }
                    for (auto& args : r.dispatchArgs) if (!args) args = MakeBuffer(HitQueueLayout::ArgsBytes);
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
        if (wave && !(r.split.mask&2u) && !r.waveFailed && !r.waveSecond)
        {
            try
            {
                if (!Pipeline(r.waveSecond,log,"WaveSecond",DxrWaveSecondShader)) return false;
            }
            catch (const std::exception& ex)
            {
                r.waveFailed=true;
                log("DX12 inline continuation unavailable: %s",ex.what());
            }
        }
        if (wave && !diffuse.waveReady && !r.waveFailed)
        {
            try
            {
                if ((splitFirst || (PrepareRasterDiffuse(true,log) &&
                    Pipeline(r.waveGlossy,log,"WaveGlossy",DxrWaveGlossyShader))) &&
                    Pipeline(r.waveThird,log,"WaveThird",DxrWaveThirdShader))
                {
                    const uint64_t pixels = uint64_t(texWidth)*texHeight;
                    if (pixels > (1ull<<24) || pixels*(PathStateBytes+sizeof(UINT)) > 384ull*1024*1024) throw std::runtime_error("path buffers above 384 MiB");
                    if (!r.pathStates) r.pathStates = MakeBuffer(UINT(pixels*PathStateBytes));
                    if (!r.continuations) r.continuations = MakeBuffer(UINT(pixels*4));
                    diffuse.waveReady = true;
                    log("DX12 wavefront PT ready, %.1f MiB",double(pixels)*(PathStateBytes+sizeof(UINT))/1048576);
                }
            }
            catch (const std::exception& ex)
            {
                r.waveFailed = true;
                log("DX12 wavefront unavailable, using unified PT: %s",ex.what());
            }
        }
        if (wave && !diffuse.waveReady && !r.waveFailed && !r.bounce) return false;
        r.useWave = wave && diffuse.waveReady && !r.waveFailed;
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
                    scene.ReadDetailFeedback(v+FeedbackReadback/4,sample.frame);
                const bool covered = independent ? v[5] != 0 :
                    mode == Protocol::ReducedRasterView && reference && v[1] >= 0.95 * reference;
                r.canReduce = covered && v[9] == mode && frame->FrameIndex-sample.frame <= FrameSlots &&
                    frame->SceneEpoch == sample.epoch && (frame->Flags & Protocol::ReflectionFlags::HistoryValid) &&
                    sample.width == activeWidth && sample.height == activeHeight && sample.options == scene.RasterDisabled();
                if (r.reports++ % 120 == 0 || r.reportMode != v[9] || r.reportReduced != r.canReduce)
                {
                    r.reportMode = v[9];
                    r.reportReduced = r.canReduce;
                    const bool rayPrimary = sample.cameraRays && !(sample.giMode & RasterPrimary);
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
        std::memset(bytes+FrameCounterUpload,0,FrameCounterBytes);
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

void DrawVisibility(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene, UINT64 camera, bool profile)
{
    auto& r = raster;
    const UINT64 offset = slot*PacketStride;
    auto* args = r.args.Get();
    BufferUse(cmd,args,D3D12_RESOURCE_STATE_COPY_DEST,false);
    cmd->CopyBufferRegion(args,0,r.upload.Get(),offset,64);
    cmd->CopyBufferRegion(args,FrameCounterOffset,r.upload.Get(),offset+FrameCounterUpload,FrameCounterBytes);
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
    cmd->SetComputeRoot32BitConstant(4,profile ? FrameCounterOffset+GroupStart*sizeof(UINT) : 0u,1);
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
        cmd->ExecuteIndirect(r.draws.Get(),r.count,args,phase == 2 ? 64+RasterDrawBytes*r.count : 64,args,phase == 2 ? 40 : 0);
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
