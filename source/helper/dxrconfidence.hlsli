// Diffuse irradiance is nonnegative. Store agreement in the sign bits of
// the three packed halves without shortening the age, key or normal tag.
#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_UINT unsigned
#define DXR_SHARED inline constexpr
#else
#define DXR_UINT uint
#define DXR_SHARED
#endif

// Only independent fresh measurements advance the network's confidence.
DXR_SHARED bool NetworkDue(DXR_UINT confidence, DXR_UINT key, DXR_UINT serial)
{
    return confidence < 4u || ((key+serial)&3u)==0u;
}

DXR_SHARED DXR_UINT IrradianceRG(DXR_UINT rg, DXR_UINT score)
{
    return (rg & 0x7fff7fffu) | ((score&1u)<<15u) | ((score&2u)<<30u);
}

DXR_SHARED DXR_UINT IrradianceB(DXR_UINT b, DXR_UINT score)
{
    return (b & 0x7fffu) | ((score&4u)<<13u);
}

DXR_SHARED DXR_UINT IrradianceScore(DXR_UINT rg, DXR_UINT b)
{
    return ((rg>>15u)&1u) | ((rg>>30u)&2u) | ((b>>13u)&4u);
}

// A new entry starts at one. Promotions and spatial estimates never add
// observations. A sharp change requires a fresh measurement next time.
DXR_SHARED DXR_UINT UpdateAgreement(DXR_UINT score, float error, float scale)
{
    if (error > 0.04f+0.5f*scale) return 0u;
    if (error > 0.015f+0.18f*scale) return score > 1u ? score-1u : 1u;
    return score < 7u ? score+1u : 7u;
}

DXR_SHARED DXR_UINT RefreshInterval(DXR_UINT score, DXR_UINT nominal)
{
    if (!score) return 1u;
    if (score == 1u) return 2u;
    if (score >= 4u && nominal < 7u) return nominal+1u;
    return nominal;
}

// Exact integers 1..2048 fit in raster guide W (FP16). Zero means
// unavailable. Bits 0..5 store quarter-stop luminance, 6..8 track a
// smoothed squared difference, and 9..10 count validated transitions.
// With zero transitions, reserve variation 7 for a measured discontinuity.
// A first observation has no evidence of either stability or a change.
DXR_SHARED DXR_UINT GiVariation(DXR_UINT previous, DXR_UINT luminanceBin)
{
    if (!previous || previous > 2048u) return 1u+luminanceBin;
    DXR_UINT bits = previous-1u;
    DXR_UINT prior = bits&63u;
    DXR_UINT delta = prior > luminanceBin ? prior-luminanceBin : luminanceBin-prior;
    if (delta >= 6u) return 1u+luminanceBin+(7u<<6u);
    DXR_UINT age = bits>>9u;
    // Discard the marker before accumulating the next transition.
    DXR_UINT history = age ? ((bits>>6u)&7u) : 0u;
    DXR_UINT variation = (2u*history+delta*delta)/3u;
    if (age < 3u) ++age;
    if (variation > 7u) variation = 7u;
    return 1u + (luminanceBin | (variation<<6u) | (age<<9u));
}

DXR_SHARED DXR_UINT GiSearchCount(DXR_UINT packed, DXR_UINT loadLevel, DXR_UINT phase)
{
    if (!packed || packed > 2048u || (phase&3u)==0u) return 4u;
    DXR_UINT bits = packed-1u;
    DXR_UINT variation = (bits>>6u)&7u;
    if ((bits>>9u)<3u || variation>1u || (bits&63u)==63u) return 4u;
    return loadLevel>=4u && !variation ? 1u : 2u;
}

// A second independent address in the same power-of-two bank. The
// nonzero low bit prevents aliasing with this key's primary address.
DXR_SHARED DXR_UINT AlternateSlot(DXR_UINT key, DXR_UINT tag, DXR_UINT mask)
{
    DXR_UINT mixed = (key^(key>>16u))*0x9e3779b9u;
    // The finer octahedral normal and side occupy nine low tag bits.
    // An even stride keeps the alternate disjoint from the primary.
    DXR_UINT normalOffset = (tag&511u)*0x85ebca6au;
    return (key^((mixed>>8u)|1u)^normalOffset)&mask;
}

// Age includes promotions. Eight is the invalid sentinel, also for
// records from a future frame or the current write generation.
DXR_SHARED DXR_UINT IrradianceAge(DXR_UINT elapsed, DXR_UINT stored)
{
    if (!elapsed || elapsed>7u || stored>7u-elapsed) return 8u;
    return elapsed+stored;
}

// Prefer a valid match, then the younger copy. On a double miss
// replace the older entry. Ties always keep the primary address.
DXR_SHARED bool ChooseAlternate(bool matchA, DXR_UINT ageA, bool matchB, DXR_UINT ageB)
{
    bool a = matchA && ageA<8u;
    bool b = matchB && ageB<8u;
    if (a != b) return b;
    return a ? ageB<ageA : ageB>ageA;
}

// A diffuse segment reaches at most 18 metres. Scale by accumulated
// footprint as well as local distance to keep nearby surfaces fine.
DXR_SHARED DXR_UINT DistantLevel(float width, float distanceHit)
{
    if (width>=2.5f && distanceHit>=14.f) return 5u;
    if (width>=1.25f && distanceHit>=12.f) return 4u;
    return 3u;
}

DXR_SHARED bool ParentTrusted(DXR_UINT age, DXR_UINT score)
{
    return age<=2u && score>=3u;
}

// Primary RIS has no DI reservoir. M=0 (bits 8..11) keeps this
// record out of spatial DI. Bits 12..13 remain the moving-shadow age.
// The blocker itself lives in the low half of the second history word.
DXR_SHARED DXR_UINT LampHintWord(DXR_UINT id, DXR_UINT stamp, DXR_UINT life)
{
    if (id > 255u || !life || life > 3u) return 0u;
    return (stamp<<16u) | (life<<14u) | id;
}

DXR_SHARED DXR_UINT LampHintLife(DXR_UINT word)
{
    return (word & 0x3f00u) ? 0u : (word>>14u)&3u;
}

// Conditional distribution inside an equiprobable pair of tree slots.
// The estimator still represents the original uniform average.
DXR_SHARED float LampPairProbability(bool blocked)
{
    return blocked ? 0.25f : 0.75f;
}

DXR_SHARED float LampPairCorrection(bool blocked)
{
    return 0.5f/LampPairProbability(blocked);
}

// DI reservoirs have nonzero multiplicity. Bits 14..15 track how
// often the temporal estimate agreed with the fresh tail at this pixel.
DXR_SHARED DXR_UINT DiAgreement(DXR_UINT word, float previous, float fresh)
{
    if (!(word & 0x0f00u) || (word & 0x3000u) || !(fresh > 0.0f) ||
        !(previous >= 0.9f*fresh && previous <= 1.1f*fresh)) return 0u;
    DXR_UINT score = (word>>14u)&3u;
    return score < 3u ? score+1u : 3u;
}

DXR_SHARED DXR_UINT DiSearchCount(DXR_UINT score, DXR_UINT phase)
{
    return score == 3u && (phase&3u) ? 1u : 4u;
}

// This is an upper bound on the update period. Reprojection failure,
// disocclusion and moving shadows can always demand a fresh observation.
DXR_SHARED DXR_UINT GiUpdatePeriod(DXR_UINT packed, DXR_UINT level, bool distantMatte)
{
    if (!packed || packed > 2048u) return 1u;
    DXR_UINT bits = packed-1u;
    DXR_UINT variation = (bits>>6u)&7u;
    if ((bits&63u)==63u || variation >= 5u) return 1u;
    if (variation > 1u) return 2u;
    // Sparse reservoir visits frequently restart the measurement history.
    // Keep the rotating owner due until three stable transitions agree.
    return distantMatte && level >= 6u && variation == 0u && (bits>>9u)==3u ? 8u : 4u;
}

DXR_SHARED bool DeferGiOwner(DXR_UINT serial, DXR_UINT salt)
{
    // One of each pair of visits to a given rotating corner. Stagger
    // adjacent frames and cells instead of skipping a whole four-frame run.
    return ((serial ^ (serial>>2u) ^ salt)&1u) != 0u;
}

#undef DXR_SHARED
#undef DXR_UINT
#ifdef __cplusplus
}
#endif
