// Each group owns a disjoint interval of one scene buffer. The descriptor
// index is uniform across the group. Source and target offsets are bytes.
ByteAddressBuffer jobs : register(t0);
ByteAddressBuffer inputs[] : register(t1);
RWByteAddressBuffer target : register(u0);

[numthreads(64,1,1)]
void Scatter(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint4 job = jobs.Load4(group.x * 16u);
    for (uint at = lane * 4u; at < job.w; at += 256u)
        target.Store(job.z + at, inputs[job.x].Load(job.y + at));
}
