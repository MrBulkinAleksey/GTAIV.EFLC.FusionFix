// The opaque receiver owns depth tests. Each specular branch reprojects
// the image of its endpoint, independently of the transmitted background.
struct LayerGuide
{
    float2 velocity;
    float depth;
    float3 normal;
    float roughness;
    float3 diffuse;
    float3 specular;
};

struct LayerRecord
{
    uint stamp, key, surface, normal, rg, bz;
};
RWStructuredBuffer<LayerRecord> layerHistory : register(u74);

uint LayerAddress(uint2 pixel, uint branchId)
{
    return Hash((pixel.x+pixel.y*renderSize.x) ^ branchId);
}

float3 ResolveSpecularLayer(uint2 pixel, uint branchId, HitInfo h, float3 endpoint,
    float3 origin, float3 n, float3 oldOrigin, float3 oldNormal, bool stable,
    float3 radiance, out LayerGuide guide, bool filmLayer = false)
{
    guide = (LayerGuide)0;
    if (!(h.t > 0.0) || !all(isfinite(radiance))) return radiance;
    float3 image = origin+reflect(endpoint-origin,n)-EyePosition();
    float3 prevImage = oldOrigin+reflect(endpoint+h.motion.xyz-oldOrigin,oldNormal)-EyePosition();
    float4 prev = mul(relativeWorldToPreviousClip,float4(prevImage,1.0));
    float z = dot(worldToClip[3].xyz,image);
    if (!(z > nearClip) || z > 65504.0 || !all(isfinite(prev))) return radiance;
    float2 uv = (float2(pixel)+0.5-jitter)/float2(renderSize);
    float2 oldUV = prev.xy/max(1e-5,prev.w)*float2(0.5,-0.5)+0.5;
    float3 virtualN = reflect(h.worldNormal,n);
    guide.normal = virtualN;
    guide.roughness = SpecularRoughness(h);
    guide.diffuse = saturate(h.albedo)*(1.0-h.metallic);
    guide.specular = lerp(h.specular.xxx,saturate(h.albedo),h.metallic);
    if (h.family & 2048u)
    {
        float film = CoatFresnel(h,1.0);
        guide.specular = film + guide.specular*(1.0-film)*(1.0-film);
    }
    bool valid = stable && !h.emissionChanged && !h.ticker && (!h.dynamic || h.motion.w > 0.0);
    if (valid && prev.w > nearClip)
    {
        guide.depth = z;
        guide.velocity = clamp(oldUV-uv,-1.0,1.0);
    }
    if (!(passOptions.w & 2u) || !valid) return radiance;

    uint surface = Hash(h.historyOwner ^ Hash(h.meshKey) ^ h.diffuseSlot ^ cacheEpoch);
    uint key = LayerAddress(pixel,branchId);
    // Independent banks prevent clearcoat from evicting glass or mirrors.
    uint slots = filmLayer ? splitOptions.z : splitOptions.y;
    if (!slots) return radiance;
    uint bank = filmLayer ? 2u*splitOptions.y : 0u;
    uint base = (frame&1u)*slots;
    if (filmLayer) SamplingEvent(6u);
    bool consecutive = (giMode & RasterIndependent) ? (giMode & RasterHistoryValid) != 0u : (flags & FlagHistoryValid) != 0u;
    float2 previous = oldUV*float2(renderSize)+previousJitter;
    [branch] if (consecutive && prev.w > nearClip && all(previous >= 0.0) && all(previous < float2(renderSize)))
    {
        uint oldKey = LayerAddress(uint2(previous),branchId);
        LayerRecord old = layerHistory[bank+(base^slots)+(oldKey&(slots-1u))];
        float2 bz = UnpackHalf2(old.bz);
        if (old.stamp == frame-1u && old.key == oldKey && old.surface == surface &&
            abs(bz.y-prev.w) < max(0.025,0.008*prev.w) && dot(virtualN,UnpackOctUint(old.normal)) > 0.975)
        {
            float3 prior = float3(UnpackHalf2(old.rg),bz.x);
            float peak = max(0.03,RadiancePeak(radiance));
            float change = RadiancePeak(abs(prior-radiance))/peak;
            // Do not drag small bright sources across a disocclusion.
            if (all(isfinite(prior)))
            {
                float blend = (filmLayer ? 0.55 : 0.72)*(1.0-smoothstep(0.12,0.75,change));
                if (filmLayer && blend > 0.0) SamplingEvent(7u);
                radiance = lerp(radiance,prior,blend);
            }
        }
    }

    // Only the first claimant writes this slot. A collision loses a
    // history sample, never the current radiance or another path's guide.
    uint slot = bank+base+(key&(slots-1u));
    uint stamp;
    InterlockedExchange(layerHistory[slot].stamp,frame,stamp);
    if (filmLayer && stamp == frame) SamplingEvent(46u);
    if (stamp != frame)
    {
        uint2 oct = uint2(round(saturate(PackOctNormal(virtualN)*0.5+0.5)*65535.0));
        uint3 c = f32tof16(clamp(radiance,0.0,65504.0));
        layerHistory[slot].key = key;
        layerHistory[slot].surface = surface;
        layerHistory[slot].normal = oct.x | (oct.y<<16u);
        layerHistory[slot].rg = c.x | (c.y<<16u);
        layerHistory[slot].bz = c.z | (f32tof16(z)<<16u);
    }
    return radiance;
}
