// Recover the previous contact point from its stored clip W and receiver
// motion. Solve the previous clip X,Y,W rows for displacement in world space.
// A tangent plane approximates small translations on a curved clearcoat.
// Reject large displacements and let the reflected depth/normal test reject
// rotations. The rough base keeps its own motion and denoiser history.
bool PreviousFilmContact(uint2 p, float3 contact, out float3 previous)
{
    previous = contact;
    uint index = p.y*renderSize.x+p.x;
    float depth = f16tof32(rasterSurfaces[index].material.w & 65535u);
    if (!(depth > nearClip)) return false;
    float2 uv = (float2(p)+0.5-jitter)/float2(renderSize)+rasterMotion[p];
    float3 x = relativeWorldToPreviousClip[0].xyz;
    float3 y = relativeWorldToPreviousClip[1].xyz;
    float3 w = relativeWorldToPreviousClip[3].xyz;
    float det = dot(x,cross(y,w));
    if (abs(det)<1e-6) return false;
    float4 projected = mul(relativeWorldToPreviousClip,float4(contact-EyePosition(),1.0));
    float3 delta = float3((uv-0.5)*float2(2,-2),1.0)*depth-projected.xyw;
    float3 offset = (delta.x*cross(y,w)+delta.y*cross(w,x)+delta.z*cross(x,y))/det;
    if (!all(isfinite(offset)) || dot(offset,offset)>0.25) return false;
    previous += offset;
    return true;
}

// Water and path queues have retired before the film list starts.
// Use their per-pixel scratch to carry the exact filtered normal and weight.
RayDesc FilmRay(RayDesc camera, HitInfo h, float3 n, float3 contact)
{
    float bias = OriginBias(contact,h.t);
    RayDesc ray;
    ray.Origin = contact+RayFace(h)*bias;
    ray.Direction = reflect(camera.Direction,n);
    ray.TMin = 0.5*bias;
    ray.TMax = min(maxRayDistance,SharpReflectionRange);
    return ray;
}

float FilmWeight(RayDesc camera, HitInfo h, float3 n, float share)
{
    float nv = saturate(-dot(camera.Direction,n));
    return nv>0.0 ? share*CoatFresnel(h,nv) : 0.0;
}

bool IntersectSharp(inout RayDesc ray, out bool water, out SurfaceHit surface, out float3x4 transform)
{
    float waterT;
    water = IntersectWater(ray,waterT);
    if (water) ray.TMax = waterT;
    bool detailed = (rasterCounts[GeometryHeader]&2u) != 0u;
    return IntersectMaterial(ray,RAY_FLAG_NONE,false,true,surface,transform,detailed ? CameraMask : WorldMask);
}

bool EvaluateSharp(RayDesc ray, float cameraDistance, SurfaceHit surface, float3x4 transform, out HitInfo other)
{
    return EvaluateSurface(ray,false,surface,transform,other,PixelCone()*(cameraDistance+surface.t));
}

float3 SharpWater(RayDesc ray)
{
    float3 at = ray.Origin+ray.TMax*ray.Direction;
    return WaterInterface(at,ray.Direction,SecondaryWaterNormal(at,ray.Direction));
}

float3 SharpSegment(RayDesc ray, float reach, bool finiteEndpoint, float3 radiance,
    float4 emission, float source, uint tag)
{
    // Sky captures already include atmosphere. Only the near emitter
    // and solid or water endpoints need additional air along this ray.
    float4 air = float4(0,0,0,1);
    if (finiteEndpoint) air = ReflectedAir(ray,reach);
    float sourceAir = air.a;
    if (source > 0.0 && source < reach) sourceAir = ReflectedAir(ray,source,true).a;
    emission.rgb *= sourceAir;
    return CompositeThroughPanes(ray,reach,8u | StorefrontMask,radiance*air.a,emission,source,tag,0.0)+air.rgb;
}

[numthreads(64,1,1)]
void IntersectRasterFilm(uint3 tid : SV_DispatchThreadID)
{
    uint job = tid.x + tid.y*DispatchRow*64u;
    uint total = BatchCount(rasterCounts[FilmJobs]);
    if (job >= total) return;
    uint index = waterJobs[dispatchIndex*splitOptions.w+job];
    HitInfo h = RasterMaterial(rasterSurfaces[index]);
    RayDesc camera = CameraSegment(uint2(index%renderSize.x,index/renderSize.x));
    float3 n = FilmReflectionNormal(index,h.worldNormal);
    float weight = FilmWeight(camera,h,n,SharpFilmShare(h));
    RayDesc ray = FilmRay(camera,h,n,camera.Origin+camera.Direction*h.t);
    HitPacket packet = (HitPacket)0;
    packet.flags = PacketSkip;
    [branch] if (weight>0.0 && dot(ray.Direction,RayFace(h))>0.0)
    {
        bool water;
        SurfaceHit surface;
        float3x4 transform;
        RasterCount(FilmRays);
        bool found = IntersectSharp(ray,water,surface,transform);
        packet = PackSurface(index,surface,found,water,ray.TMax);
        PathState state;
        state.origin = n;
        state.direction = asuint(weight);
        state.weightCone = uint2(asuint(ray.TMax),0u);
        pathStates[index] = state;
        if (found) SamplingEvent(25u);
        else if (water) SamplingEvent(26u);
        else SamplingEvent(27u);
    }
    else SamplingEvent(28u);
    PublishHit(FilmBins,total,packet);
}

// A mirror often sees a surface outside the camera frustum. Cache its
// local outgoing radiance separately from diffuse irradiance. Never store
// foreground panes, fog, emission along the ray or the receiver Fresnel.
float3 FilmLighting(HitInfo h, SurfaceHit surface, float3 at, float3 view)
{
    bool eligible = (hybridInfo.x & HybridFilm) && (giMode & RasterWorldCache) && (giMode & RasterBounceCache) &&
        !(hybridInfo.y & (ReferenceFrame|NoFilmLighting)) && BroadDielectric(h) &&
        h.staticBuilding && !(h.family & 512u) && h.metallic<=0.01 && h.specular<=0.05 &&
        !surface.moving && !any(surface.shift!=0.0) && dot(view,h.worldNormal)>0.45 && !areaCount;
    [branch] if (eligible) eligible = !HasEmitterGuide(at+RayFace(h)*OriginBias(at,h.t));
    uint key=0u, tag=0u, revision=0u;
    [branch] if (eligible)
    {
        bool changing;
        revision = DiffuseRevision(at,changing);
        if (changing)
        {
            SamplingEvent(FilmTransient);
            eligible = false;
        }
    }
    [branch] if (eligible)
    {
        SamplingEvent(38u);
        int3 cell = int3(floor(at*16.0));
        uint2 dir = uint2(round(saturate(PackOctNormal(view)*0.5+0.5)*63.0));
        uint identity = Hash(Hash(h.meshKey)^surface.primitiveId);
        identity = Hash(identity^h.slot)^Hash(h.diffuseSlot^Hash(h.family));
        uint3 tint = uint3(round(saturate(h.albedo)*127.0));
        uint paint = tint.x|(tint.y<<7u)|(tint.z<<14u)|(uint(round(saturate(h.roughness)*31.0))<<21u)|
            (uint(round(saturate(h.specular)*1023.0))<<26u);
        uint material = Hash(identity^Hash(paint)^Hash(dir.x|(dir.y<<6u)));
        key = RadianceKey(cell,revision^material,h.worldNormal,h.frontFace);
        uint2 oct = uint2(round(saturate(PackOctNormal(h.worldNormal)*0.5+0.5)*127.0));
        tag = Hash(CellTag(cell,0u)^Hash(oct.x|(oct.y<<7u))^identity)&65535u;
        if (giMode & RasterHistoryValid)
        {
            uint4 old = worldBounce[2u*WorldSlots+((frame^1u)&1u)*FilmLightingSlots+(key&(FilmLightingSlots-1u))];
            float3 value = float3(UnpackHalf2(old.y),f16tof32(old.z&65535u));
            // No promotion. Every hit has to be shaded again next frame.
            if (frame-old.w==1u && old.x==key && (old.z>>16u)==tag && all(isfinite(value)))
            {
                SamplingEvent(39u);
                return value;
            }
        }
    }
    float3 result = RebuiltLight(h,at,view,SurfaceLightOptions(true));
    if (eligible && all(isfinite(result)) && all(abs(result)<=65504.0))
    {
        uint slot = 2u*WorldSlots+(frame&1u)*FilmLightingSlots+(key&(FilmLightingSlots-1u));
        uint prior;
        InterlockedExchange(worldBounce[slot].w,frame,prior);
        if (prior!=frame)
            worldBounce[slot].xyz = uint3(key,RasterHalf(result.rg),(tag<<16u)|f32tof16(result.b));
    }
    return result;
}

// One deterministic ray per polished primary pixel.
float3 SharpFilmReflection(uint index, RayDesc camera, HitInfo h, float share, uint job)
{
    float3 contact = camera.Origin+camera.Direction*h.t;
    float3x4 transform;
#ifdef DXR_SPLIT_FILM
    PathState state = pathStates[index];
    float3 n = state.origin;
    float weight = asfloat(state.direction);
    RayDesc ray = FilmRay(camera,h,n,contact);
    ray.TMax = asfloat(state.weightCone.x);
    HitPacket packet = splitHits[job];
    bool water = (packet.flags & PacketWater)!=0u;
    bool found = (packet.flags & PacketFound)!=0u;
    SurfaceHit surface = UnpackSurface(packet);
    transform = (float3x4)0;
    if (found) transform = InstanceTransform(surface.instanceId);
    bool allowReuse = true;
#else
    float3 n = FilmReflectionNormal(index,h.worldNormal);
    float weight = FilmWeight(camera,h,n,share);
    RayDesc ray = FilmRay(camera,h,n,contact);
    if (weight<=0.0 || dot(ray.Direction,RayFace(h))<=0.0) return 0.0;
    bool water;
    SurfaceHit surface;
    RasterCount(FilmRays);
    bool found = IntersectSharp(ray,water,surface,transform);
    bool allowReuse = !(hybridInfo.y & ReferenceFrame);
#endif
    float3 radiance = 0.0;
    HitInfo other = (HitInfo)0;
    bool cached = false;
    if (found && allowReuse && (hybridInfo.x & HybridFilm) && (giMode & RasterBounceCache))
        cached = CachedRasterEndpoint(ray,surface,other,radiance,true);
    if (found && !cached) SamplingEvent(29u);
    [branch] if (found && !cached) found = EvaluateSharp(ray,h.t,surface,transform,other);
    float reach = found ? other.t : ray.TMax;
    [branch] if (found)
    {
        if (rasterCounts[GeometryHeader] && WaveIsFirstLane()) ReportGeometry(other.meshKey,1u);
        float3 at = ray.Origin+other.paneOffset+other.t*ray.Direction;
        [branch] if (!cached) radiance = FilmLighting(other,surface,at,-ray.Direction);
    }
    else if (water)
    {
        // The rough path already owns this pixel's single water queue slot.
        radiance = SharpWater(ray);
    }
    else if (ray.Direction.z > 0.0)
    {
        uint kind;
        radiance = SkyRadiance(ray.Direction,kind);
        if (kind == 1u) RasterCount(FilmCamera);
        else if (kind == 2u) RasterCount(FilmEnvironment);
        else RasterCount(FilmFallback);
    }
    else radiance = 0.0;

    // A sky capture already includes the atmosphere. Only integrate the
    // extra air to an actual reflected surface or a nearer foreground light.
    float source;
    uint tag;
    uint mask = 8u | StorefrontMask;
    float4 emission = ReflectionEmission(ray,reach,source,tag,EmitterCoverOwner(other),mask);
    if ((hybridInfo.y & MirrorLayer) && (passOptions.w & 2u) && found && !cached &&
        !tag && source < 0.0 && !any(other.paneOffset != 0.0))
    {
        uint2 pixel = uint2(index%renderSize.x,index/renderSize.x);
        float3 oldContact = contact;
        bool stable = true;
        if (h.dynamic) stable = PreviousFilmContact(pixel,contact,oldContact);
        LayerGuide filmGuide;
        radiance = ResolveSpecularLayer(pixel,Hash(h.historyOwner^0x75cf2b91u),other,
            ray.Origin+reach*ray.Direction,contact,n,oldContact,n,stable,radiance,filmGuide,true);
    }
    float3 reflected = SharpSegment(ray,reach,found || water,radiance,emission,source,tag);
    return all(isfinite(reflected)) ? max(0.0,reflected)*weight : 0.0;
}

// Keep the second material and water query trees out of CompositeRaster.
// The driver compiles these kernels separately. Only the filtered primary
// radiance is updated here, before foreground glass, fog and optical overrides.
[numthreads(8,8,1)]
void ShadeRasterFilm(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 p = tid.xy;
    uint job = (group.y*DispatchRow+group.x)*64u+lane;
    if (hybridInfo.x & HybridFilm)
    {
#ifdef DXR_SPLIT_FILM
        if (job >= BatchCount(rasterCounts[FilmJobs])) return;
        if (splitHits[job].flags & PacketSkip) return;
        uint pixel = splitHits[job].record;
#else
        if (job >= rasterCounts[FilmJobs]) return;
        uint pixel = waterJobs[job];
#endif
        p = uint2(pixel%renderSize.x,pixel/renderSize.x);
    }
    else if (any(p >= renderSize)) return;
    uint index = p.y*renderSize.x+p.x;
    RasterSurface s = rasterSurfaces[index];
    const uint mask = (1u<<31u) | (1u<<28u) | 2048u;
    if ((s.material.y & mask) != 2048u || asfloat(s.geometry.x) <= 0.0) return;
    HitInfo hit = RasterMaterial(s);
    float share = SharpFilmShare(hit);
    if (share <= 0.0) return;
    float3 film = SharpFilmReflection(index,CameraSegment(p),hit,share,job);
    if (CameraOutput() == CameraFilm) WriteCameraOutput(p,film);
    float4 base = litComposite[p];
    litComposite[p] = float4(min(base.rgb+film,65504.0),base.a);
}
