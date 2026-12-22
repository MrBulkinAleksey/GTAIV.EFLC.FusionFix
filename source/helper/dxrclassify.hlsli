bool IsSsrSkipped(uint2 coord)
{
    if ((flags & FlagHasSsrMask) == 0u)
        return false;
    uint ssrW, ssrH;
    ssrTrace.GetDimensions(ssrW, ssrH);
    if (ssrW == 0u || ssrH == 0u)
        return false;
    const int2 maxP = int2(min(uint2(ssrW, ssrH), max(renderSize / 2u, 1u))) - 1;
    const int2 p = min(int2(coord >> 1), maxP);
    // Raw SSRTrace_PS alpha is -1 for no surface, -0.25 for a pane replay
    // awaiting DXR, [-1/8,0) for a facade fallback, zero for a miss and
    // positive for SSR hit confidence.
    // Keep a cardinal margin for motion. On odd grids a diagonal
    // resolve can also use this DXR pixel even with a static camera.
    if (ssrTrace[p].a < 0.85)
        return false;
    const float minNeighbor = min(
        min(ssrTrace[max(p - int2(1, 0), int2(0, 0))].a, ssrTrace[min(p + int2(1, 0), maxP)].a),
        min(ssrTrace[max(p - int2(0, 1), int2(0, 0))].a, ssrTrace[min(p + int2(0, 1), maxP)].a));
    if (!(minNeighbor >= 0.85)) return false;
    [branch] if (SsrNeedsDiagonal(coord.x,coord.y,renderSize.x,renderSize.y))
        return ssrTrace[max(p - 1, 0)].a >= 0.85;
    return true;
}

[numthreads(64, 1, 1)]
void ResetTiles(uint index : SV_GroupIndex)
{
    if (!(flags & FlagProfile))
    {
        // Only the two indirect dispatch counts are live without profiling.
        if (!index)
        {
            workList[0] = 0u;
            workList[WaterTileCountIndex] = 0u;
        }
    }
    else
    {
        // Slots 72..75 are per-frame states. All other counters start at zero.
        for (uint j = index; j < LENS_START; j += 64u)
        {
            uint value = 0u;
            if (j == 72u) value = (flags & FlagHistoryValid) ? 0u : 1u;
            if (j == 73u) value = (changedCoverage & FlagScreenAO) ? 1u : 0u;
            if (j == 74u) value = (changedCoverage & FlagScreenGI) ? 1u : 0u;
            if (j == 75u) value = guideFeedback == 2u ? 1u : 0u;
            workList[j] = value;
        }
    }
    if (guideFeedback)
    {
        for (uint i = index; i < GuideTiles; i += 64u)
        {
            uint age = 0u;
            if (guideFeedback == 2u)
                age = GuideMissAge(workList[GUIDE_AGES + i],workList[GUIDE_OBSERVATIONS + i]);
            workList[GUIDE_AGES + i] = age;
            workList[GUIDE_OBSERVATIONS + i] = 0u;
        }
    }
    if (passOptions.w & CaptureLensReport)
        for (uint j = 0u; j < LensWords; ++j)
            workList[LENS_START + index + j * 64u] = 0u;
}

// Age follows the compact list, indexed by screen tile.
uint AgeAddress(uint2 tile)
{
    const uint2 grid = (renderSize + 7u) / 8u;
    return ReflectionTileBase + grid.x * grid.y + tile.y * grid.x + tile.x;
}

groupshared uint occupied, priorTileState;
groupshared float ssrTile[36];
bool SharedSsrSkip(uint2 p)
{
    // One 4x4 half-resolution tile with a one-texel guard band.
    uint2 q = uint2(SsrTileAxis(p.x,renderSize.x),SsrTileAxis(p.y,renderSize.y));
    int k = 7 + int(q.x + 6u*q.y);
    float center = ssrTile[k];
    if (center < 0.85) return false;
    float rim = min(min(ssrTile[k-1],ssrTile[k+1]),min(ssrTile[k-6],ssrTile[k+6]));
    if (rim >= 0.85)
    {
        // The extra tap already lives in the one-texel guard band.
        return !SsrNeedsDiagonal(p.x,p.y,renderSize.x,renderSize.y) || ssrTile[k-7] >= 0.85;
    }
    // Keep the conservative footprint for car paint and silhouette edges.
    // The four samples contributing to this pixel must all be above the
    // zero-DXR threshold in SSR.fx, including the diagonal.
    if (center < 0.97 || rim < 0.65 || !(flags & FlagHistoryValid) || !(passOptions.w & HasMaterialGuide))
        return false;
    int dx = SsrGuideStep(p.x,renderSize.x);
    int dy = 6 * SsrGuideStep(p.y,renderSize.y);
    if (min(ssrTile[k+dx+dy],min(ssrTile[k+dx],ssrTile[k+dy])) < 0.92) return false;
    if ((uint(materialId[p]*255.0+0.5) & 7u) == 2u || reflectionGuide[p].w < 0.0) return false;
    CountEvent(55);
    return true;
}

#include "dxrgbuffer.hlsli"

[numthreads(8, 8, 1)]
void Classify(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    const bool reflections = (flags & FlagReflections) != 0u;
    const bool sharedMask = reflections && (flags & FlagHasSsrMask) && !(qualityFlags & DisableSsrCoverage);
    // Keep the frame stamp tile even with zero receivers.
    if (reflections && lane == 0u)
    {
        occupied = all(group.xy == 0u) ? 1u : 0u;
        priorTileState = 0u;
        [branch] if ((flags & FlagTiles) && (flags & FlagHistoryValid))
            priorTileState = PreviousTileState(workList[AgeAddress(group.xy)],frame);
    }
    if (sharedMask)
    {
        if (lane < 36u)
        {
            uint w,h;
            ssrTrace.GetDimensions(w,h);
            int2 hi = int2(min(uint2(w,h),max(renderSize/2u,1u)))-1;
            uint2 start = uint2(SsrGuideAxis(group.x*8u,renderSize.x),SsrGuideAxis(group.y*8u,renderSize.y));
            int2 tap = int2(start + uint2(lane%6u,lane/6u))-1;
            ssrTile[lane] = all(hi >= 0) ? ssrTrace[clamp(tap,0,hi)].a : 0.0;
        }
    }
    uint2 nominal;
    bool inside;
    if (reflections)
    {
        GroupMemoryBarrierWithGroupSync();
        const uint local = ClassifyPixel(lane,frame);
        nominal = group.xy * 8u + uint2(local & 7u, local >> 3u);
        inside = all(nominal < renderSize);
    }
    else
    {
        const uint local = ClassifyLightingPixel(lane,frame);
        nominal = group.xy * 16u + uint2(local & 15u, local >> 4u);
        inside = all((nominal & ~1u) < renderSize);
        // Keep the before-unprojection counter comparable with full dispatch.
        if ((flags & FlagProfile) && !lane && all(group.xy == 0u))
            InterlockedAdd(workList[76],renderSize.x * renderSize.y - ReceiverCells(renderSize.x,renderSize.y));
    }
    const uint2 p = min(nominal,renderSize - 1u);
    const bool owner = (passOptions.w & HasSurfaceDispatch) &&
        ClassifyOwner(lane,reflections,p.x,p.y,renderSize.x,renderSize.y);
    uint2 material;
    uint receiver = ResolveVisibility(p,nominal,inside,sharedMask,owner,ClassifyAnchor(lane,reflections),material);
    if ((passOptions.w & HasReceiverMaterials) && (receiver & LightSurface))
    {
        uint index = ReceiverIndex(p >> 1u);
        receiverMaterials[index] = material.x;
        receiverMaterials[index + ReceiverCells(renderSize.x,renderSize.y)] = material.y;
    }
    // Direct tracing and the compact lighting-only dispatch visit every entry.
    if (!reflections || !(flags & FlagTiles))
    {
        if (inside) rasterSurfaces[SurfaceIndex(p)] = receiver;
        return;
    }
    uint tileFlags = 0u;
    if (inside && (receiver & ReflectSurface))
    {
        tileFlags = 1u;
        if ((flags & FlagHistoryValid) && ((flags & FlagAdaptive) || budgetPressure > 0.0))
        {
            float4 old = reflectionGuide[p];
            if (old.w < 0.0) tileFlags |= 2u;
            if (!(qualityFlags & DisableSparseSampling) &&
                (old.z < 1.5 || frac(abs(old.w)) < 0.26 || ReceiverRoughnessByte(receiver) < 64u))
                tileFlags |= 4u;
        }
    }
    uint waveFlags = WaveActiveBitOr(tileFlags);
    if (WaveIsFirstLane() && waveFlags) InterlockedOr(occupied,waveFlags);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u)
    {
        const bool trackAge = (flags & FlagAdaptive) || budgetPressure > 0.0;
        const bool allowCoarse = (flags & FlagAdaptive) && !(qualityFlags & DisableSparseSampling);
        workList[AgeAddress(group.xy)] = NextTileState(priorTileState,frame,occupied,trackAge,allowCoarse);
    }
    // Trace only visits listed tiles. Elsewhere only the rotating lighting
    // owner can be read, even when it must overwrite a stale hit with zero.
    if (inside && ((occupied & 1u) || owner)) rasterSurfaces[SurfaceIndex(p)] = receiver;
    if (occupied & 1u)
    {
        if (lane == 0)
        {
            uint offset;
            InterlockedAdd(workList[0], 1u, offset);
            workList[ReflectionTileBase + offset] = group.x | (group.y << 16);
        }
    }
    else if (inside)
    {
        // The shared output belongs to the host. Internal textures persist
        // until a resize. Clear the guide and motion on entry, then clear
        // each alternating history destination once for neighbouring taps.
        outputReflection[p] = 0.0;
        const uint cleared = ClearedTileHistories(priorTileState);
        [branch] if (!cleared)
        {
            reflectionMotion[p] = 0.0;
            reflectionGuide[p] = 0.0;
        }
        [branch] if (cleared < 2u)
        {
            currentReflectionColor[p] = 0.0;
            currentReflectionGeometry[p] = 0.0;
        }
    }
}

[numthreads(1, 1, 1)]
void TileArgs()
{
    const uint count = workList[0];
    dispatchArgs[0] = TileDispatchWidth(count);
    dispatchArgs[1] = TileDispatchHeight(count);
    dispatchArgs[2] = 1u;
    const uint wet = workList[WaterTileCountIndex];
    dispatchArgs[3] = TileDispatchWidth(wet);
    dispatchArgs[4] = TileDispatchHeight(wet);
    dispatchArgs[5] = 1u;
}

bool RemapTile(inout uint3 id)
{
    if ((flags & FlagTiles) == 0u) return true;
    const uint index = TileListIndex(id.x >> 3, id.y >> 3);
    if (index >= workList[0]) return false;
    const uint tile = workList[ReflectionTileBase + index];
    id.xy = uint2(tile & 65535u, tile >> 16) * 8u + (id.xy & 7u);
    return true;
}
