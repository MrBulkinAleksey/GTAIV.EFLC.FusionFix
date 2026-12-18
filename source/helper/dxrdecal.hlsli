// Shared by the ray query and the scene regression checks. A projected
// colour layer may straddle its receiver. A vertex-coloured mask is
// depth tested, allowing only sub-millimetre ray intersection error.
bool AcceptDecalDepth(bool masked, float receiverT, float layerT)
{
    return !masked || layerT <= receiverT + 0.0005f;
}

float DecalMaskCoverage(uint weights, float r, float g, float b, float vertexAlpha)
{
    float scale = float(1u << ((weights >> 24u) & 3u)) / 255.0f;
    return vertexAlpha * scale * (r * float(weights & 255u) +
        g * float((weights >> 8u) & 255u) + b * float((weights >> 16u) & 255u));
}
