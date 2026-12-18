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

#undef DXR_SHARED
#undef DXR_UINT
#ifdef __cplusplus
}
#endif
