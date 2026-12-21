// Many XBOX 360 games, such as Grand Theft Auto IV and Saints Row 2, use these mismatched functions to apply a contrast boost to the image.
// Even some modern games still make use of them, like Ghost of Tsushima.
// https://www.desmos.com/calculator/z7scbxb6vn
float3 SRGBDecode(float3 color)
{
    float3 linearSection = color / 12.92f;
    float3 clampedColor = max(color, 0.0f);
    float3 powerSection = pow((clampedColor + 0.055f) / 1.055f, 2.4f);

    return (color >= 0.04045f) ? powerSection : linearSection;
}

float3 Rec709Encode(float3 color)
{
    float3 linearSection = color * 4.5f;
    float3 powerSection = 1.099f * pow(max(color, 0.0f), 0.45f) - 0.099f;

    return (color >= 0.018f) ? powerSection : linearSection;
}
