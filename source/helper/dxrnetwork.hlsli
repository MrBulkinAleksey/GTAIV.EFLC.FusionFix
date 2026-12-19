// A small online 3-4-3 ReLU network per lighting cell. Eight uint4s
// replace eight classical records. Both banks end before the film cache.
// Predict log2(1+irradiance) to bound gradients from high-energy emitters.
uint NetworkAddress(uint key, uint serial)
{
    return (serial&1u)*WorldSlots+(key&(WorldSlots/8u-1u))*8u;
}

bool NetworkValid(uint4 header, uint key, uint tag)
{
    return header.w == frame-1u && header.x == key && header.y == tag;
}

float4 NetworkFeatures(float3 local)
{
    return float4(local*2.0-1.0,1.0);
}

float4 NetworkHidden(uint address, float4 x)
{
    float4 h;
    [unroll] for (uint j=0u;j<4u;++j)
        h[j] = max(0.0,dot(asfloat(worldBounce[address+1u+j]),x));
    return h;
}

float3 NetworkOutput(uint address, float4 hidden)
{
    float3 prediction;
    [unroll] for (uint j=0u;j<3u;++j)
        prediction[j] = dot(asfloat(worldBounce[address+5u+j]),hidden);
    return prediction;
}

bool NetworkPredict(uint key, uint tag, float3 local, out float3 prediction)
{
    prediction = 0.0;
    SamplingEvent(NetworkProbe);
    uint old = NetworkAddress(key,frame-1u);
    uint4 header = worldBounce[old];
    if (!NetworkValid(header,key,tag) || NetworkDue(header.z,key,frame) ||
        CameraStudyEnabled(StudyTrainOnly)) return false;
    float4 h = NetworkHidden(old,NetworkFeatures(local));
    float3 y = NetworkOutput(old,h);
    if (!all(isfinite(y))) return false;
    prediction = exp2(clamp(y,0.0,15.0))-1.0;
    uint address = NetworkAddress(key,frame);
    uint prior;
    InterlockedExchange(worldBounce[address].w,frame,prior);
    if (prior != frame)
    {
        worldBounce[address].xyz = header.xyz;
        [unroll] for (uint j=1u;j<8u;++j) worldBounce[address+j] = worldBounce[old+j];
    }
    SamplingEvent(NetworkReuse);
    return true;
}

void NetworkLearn(uint key, uint tag, float3 local, float3 fresh)
{
    uint address = NetworkAddress(key,frame);
    uint prior;
    InterlockedExchange(worldBounce[address].w,frame,prior);
    if (prior == frame)
    {
        SamplingEvent(NetworkCollision);
        return;
    }
    SamplingEvent(NetworkTrain);
    uint old = NetworkAddress(key,frame-1u);
    uint4 header = worldBounce[old];
    float4 x = NetworkFeatures(local);
    float3 target = log2(1.0+min(fresh,32767.0));
    if (!NetworkValid(header,key,tag))
    {
        // Tetrahedral slopes sum to zero. Initial hidden activations are
        // positive and sum to four, reproducing the first measurement.
        worldBounce[address].xyz = uint3(key,tag,1u);
        [unroll] for (uint i=0u;i<4u;++i)
        {
            float a = (i&1u) ? -0.125 : 0.125;
            float b = (i&2u) ? -0.125 : 0.125;
            worldBounce[address+1u+i] = asuint(float4(a,b,8.0*a*b,1.0));
        }
        [unroll] for (uint j=0u;j<3u;++j)
            worldBounce[address+5u+j] = asuint((0.25*target[j]).xxxx);
        SamplingEvent(NetworkReset);
        return;
    }
    float4 h = NetworkHidden(old,x);
    float3 predicted = NetworkOutput(old,h);
    float3 residual = target-predicted;
    float3 gradient = clamp(residual,-1.0,1.0);
    float4 back = 0.0;
    [unroll] for (uint j=0u;j<3u;++j)
    {
        float4 w = asfloat(worldBounce[old+5u+j]);
        back += gradient[j]*w;
        w += (0.25*gradient[j]/max(1.0,dot(h,h)))*h;
        worldBounce[address+5u+j] = asuint(clamp(w,-8.0,8.0));
    }
    [unroll] for (uint i=0u;i<4u;++i)
    {
        float4 w = asfloat(worldBounce[old+1u+i]);
        if (h[i]>0.0) w += 0.01*clamp(back[i],-1.0,1.0)*x;
        worldBounce[address+1u+i] = asuint(clamp(w,-2.0,2.0));
    }
    uint confidence = RadiancePeak(abs(residual)) > 0.35 ? 1u : min(header.z+1u,7u);
    worldBounce[address].xyz = uint3(key,tag,confidence);
}
