// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2026 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#ifndef FFX_FRAMEINTERPOLATION_H
#define FFX_FRAMEINTERPOLATION_H

struct InterpolationSourceColor
{
    FfxFloat32x3 fRaw;
    FfxFloat32x3 fLinear;
    FfxFloat32   fBilinearWeightSum;
};

InterpolationSourceColor NewInterpolationSourceColor()
{
    InterpolationSourceColor c;
    c.fRaw = FfxFloat32x3(0.0, 0.0, 0.0);
    c.fLinear = FfxFloat32x3(0.0, 0.0, 0.0);
    c.fBilinearWeightSum = 0.0;
    return c;
}

InterpolationSourceColor SampleTextureBilinear(FfxBoolean isCurrent, FfxFloat32x2 fUv, FfxFloat32x2 fMotionVector, FfxInt32x2 texSize)
{
    InterpolationSourceColor result = NewInterpolationSourceColor();

    FfxFloat32x2 fReprojectedUv = fUv + fMotionVector;
    BilinearSamplingData bilinearInfo = GetBilinearSamplingData(fReprojectedUv, texSize);

    FfxFloat32x3 fColor = FfxFloat32x3(0.0, 0.0, 0.0);
    FfxFloat32 fWeightSum = 0.0f;
    for (FfxInt32 iSampleIndex = 0; iSampleIndex < 4; iSampleIndex++) {

        const FfxInt32x2 iOffset = bilinearInfo.iOffsets[iSampleIndex];
        const FfxInt32x2 iSamplePos = bilinearInfo.iBasePos + iOffset;

        if (IsInRect(iSamplePos, ColorRectBase(), ColorRectSize()))
        {
            FfxFloat32 fWeight = bilinearInfo.fWeights[iSampleIndex];

            if (isCurrent)
                fColor += LoadCurrentBackbuffer(iSamplePos).rgb * fWeight;
            else
                fColor += LoadPreviousBackbuffer(iSamplePos).rgb * fWeight;
            fWeightSum += fWeight;
        }
    }

    //normalize colors
    fColor = (fWeightSum != 0.0f) ? fColor / fWeightSum : FfxFloat32x3(0.0f, 0.0f, 0.0f);

    result.fRaw               = fColor;
    result.fLinear            = RawRGBToLinear(fColor);
    result.fBilinearWeightSum = fWeightSum;

    return result;
}

void updateInPaintingWeight(inout FfxFloat32 fInPaintingWeight, FfxFloat32 fFactor)
{
    fInPaintingWeight = ffxSaturate(ffxMax(fInPaintingWeight, fFactor));
}

FfxFloat32x3 LinearToRawRGB(FfxFloat32x3 fLinearRgb)
{
    const FfxFloat32x3 c = ffxMax(fLinearRgb, FfxFloat32x3(0.0f, 0.0f, 0.0f));
    switch (BackBufferTransferFunction())
    {
    case 0:
    {
        const FfxFloat32x3 lo = c * 12.92f;
        const FfxFloat32x3 hi = 1.055f * ffxPow(c, FfxFloat32x3(1.0f / 2.4f, 1.0f / 2.4f, 1.0f / 2.4f)) - 0.055f;
        return FfxFloat32x3(
            c.r <= 0.0031308f ? lo.r : hi.r,
            c.g <= 0.0031308f ? lo.g : hi.g,
            c.b <= 0.0031308f ? lo.b : hi.b);
    }
    case 1:
        return ffxApproximateLinearToPQ(c * (MaxLuminance() / 10000.0f));
    case 2:
        return c * ffxBroadcast3((MaxLuminance() - MinLuminance()) / 80.0f) + ffxBroadcast3(MinLuminance() / 80.0f);
    }
    return c;
}

// Re-expose a warped sample toward the agreed screen-space lighting level when
// both real frames share the same shadow/shade at this pixel (e.g. a moving
// vehicle's shadow staying stationary in chase view over streaming asphalt).
void MatchScreenPlaceLighting(inout InterpolationSourceColor sampleColor, FfxFloat32 fLogTarget, FfxFloat32 fAgree)
{
    if (sampleColor.fBilinearWeightSum <= 0.0f || fAgree <= 0.0f)
        return;
    const FfxFloat32 fLuma = RawRGBToLuminance(sampleColor.fRaw);
    const FfxFloat32 fLogSample = log(ffxMax(fLuma, 1.0e-4f));
    const FfxFloat32 fDelta = fLogTarget - fLogSample;
    const FfxFloat32 fMismatch = ffxSaturate((abs(fDelta) - 0.18f) / 0.35f) * fAgree;
    if (fMismatch <= 0.0f)
        return;
    // Allow darkening down to 1/128 (sunlit road entering vehicle shade) and brightening up to 16x.
    const FfxFloat32 fGain = exp(clamp(fDelta, -4.852f, 2.773f) * fMismatch);
    sampleColor.fLinear *= fGain;
    sampleColor.fRaw = LinearToRawRGB(sampleColor.fLinear);
}

void computeInterpolatedColor(FfxUInt32x2 iPxPos, out FfxFloat32x3 fInterpolatedColor, inout FfxFloat32 fInPaintingWeight)
{
    const FfxFloat32x2 fUvInUpscalerOutputSpace = (FfxFloat32x2(iPxPos - ColorRectBase()) + 0.5f) / ColorRectSize();
    const FfxFloat32x2 fUvInScreenSpace       = (FfxFloat32x2(iPxPos) + 0.5f) / DisplaySize();
    const FfxFloat32x2 fLrUvInUpscalerOutputSpace = fUvInUpscalerOutputSpace * (FfxFloat32x2(RenderSize()) / GetMaxRenderSize());

    const FfxFloat32x2 fUvLetterBoxScale = FfxFloat32x2(ColorRectSize()) / DisplaySize();

    // Result in wrong pixel coordinate get motion vector. 
    // game MV are top left aligned, the function scales them to render res UV
    VectorFieldEntry gameMv;
    LoadInpaintedGameFieldMv(fUvInUpscalerOutputSpace, gameMv);

    // OF is done on the back buffers which already have black bars
    VectorFieldEntry ofMv;
    SampleOpticalFlowMotionVectorField(fUvInScreenSpace, ofMv);

    // Binarize disucclusion factor
    FfxFloat32x2 fDisocclusionFactor = FfxFloat32x2(FFX_EQUAL(ffxSaturate(SampleDisocclusionMask(fLrUvInUpscalerOutputSpace).xy), FfxFloat32x2(1.0, 1.0)));

    InterpolationSourceColor fPrevColorGame = SampleTextureBilinear(false, fUvInScreenSpace, +gameMv.fMotionVector * fUvLetterBoxScale, DisplaySize()); // Get in previous frame buffer, the color of interpolated pixel
    InterpolationSourceColor fCurrColorGame = SampleTextureBilinear(true, fUvInScreenSpace, -gameMv.fMotionVector * fUvLetterBoxScale, DisplaySize()); // Get color in current framebuffer, of color of interpolated pixel

    // Stabilize moving-caster shadows over streaming surfaces using screen-place luminance agreement.
    const FfxFloat32x2 fGameMvPx = gameMv.fMotionVector * FfxFloat32x2(DisplaySize());
    const FfxFloat32 fPlaceAgree = (dot(fGameMvPx, fGameMvPx) > 4.0f) ? 1.0f : 0.0f;
    if (fPlaceAgree > 0.0f)
    {
        const FfxFloat32x3 fPlacePrevRaw = LoadPreviousBackbuffer(FfxInt32x2(iPxPos)).rgb;
        const FfxFloat32x3 fPlaceCurrRaw = LoadCurrentBackbuffer(FfxInt32x2(iPxPos)).rgb;
        const FfxFloat32 fLogPrev = log(ffxMax(RawRGBToLuminance(fPlacePrevRaw), 1.0e-4f));
        const FfxFloat32 fLogCurr = log(ffxMax(RawRGBToLuminance(fPlaceCurrRaw), 1.0e-4f));
        const FfxFloat32 fPlaceDiff = abs(fLogPrev - fLogCurr);
        const FfxFloat32 fAgreeWeight = ffxSaturate((0.35f - fPlaceDiff) / 0.25f);
        if (fAgreeWeight > 0.0f)
        {
            const FfxFloat32 fLogPlaceTarget = 0.5f * (fLogPrev + fLogCurr);
            MatchScreenPlaceLighting(fPrevColorGame, fLogPlaceTarget, fAgreeWeight);
            MatchScreenPlaceLighting(fCurrColorGame, fLogPlaceTarget, fAgreeWeight);
        }
    }

    // Where optical flow's vector IS the game's, component for component, the two reads along it are the two reads
    // along the game's: the same function of the same arguments (the position, the vector times the same scale, the
    // size), taken from there and not made again. Where the vectors differ in either component (or one is not a
    // number) both reads are made as before. Optical flow writes no vector where it found a pixel or less of motion
    // and its field is zero there, and the game's vector is zero wherever nothing moves: this is every pixel of a
    // picture that stands still.
    InterpolationSourceColor fPrevColorOF = fPrevColorGame;
    InterpolationSourceColor fCurrColorOF = fCurrColorGame;
    if (ofMv.fMotionVector.x != gameMv.fMotionVector.x || ofMv.fMotionVector.y != gameMv.fMotionVector.y)
    {
        fPrevColorOF = SampleTextureBilinear(false, fUvInScreenSpace, +ofMv.fMotionVector * fUvLetterBoxScale, DisplaySize());
        fCurrColorOF = SampleTextureBilinear(true, fUvInScreenSpace, -ofMv.fMotionVector * fUvLetterBoxScale, DisplaySize());
    }

    FfxFloat32 fDisoccludedFactor = 0.0f;

    // Disocclusion logic
    {
        fDisocclusionFactor.x *= FfxFloat32(!gameMv.bPosOutside); // fDisocclusionFactor.x of 1 means the pos of interpolated pixel is within bounds of previous frame.
        fDisocclusionFactor.y *= FfxFloat32(!gameMv.bNegOutside); // fDisocclusionFactor.y of 1 means the pos of interpolated pixel is within bounds of current frame

        // Inpaint in bi-directional disocclusion areas
        updateInPaintingWeight(fInPaintingWeight, FfxFloat32(length(fDisocclusionFactor) <= FFX_FRAMEINTERPOLATION_EPSILON));

        FfxFloat32 t = 0.5f;
        t += 0.5f * (1 - (fDisocclusionFactor.x));
        t -= 0.5f * (1 - (fDisocclusionFactor.y));
        // Say if fDisocclusionFactor.x is 1 and fDisocclusionFactor.y = 0, then t will be 0. fInterpolatedColor will be entirely from fPrevColorGame 
        fInterpolatedColor = ffxLerp(fPrevColorGame.fRaw, fCurrColorGame.fRaw, ffxSaturate(t));
        fDisoccludedFactor = ffxSaturate(1 - ffxMin(fDisocclusionFactor.x, fDisocclusionFactor.y));

        if (fPrevColorGame.fBilinearWeightSum == 0.0f)
        {
            fInterpolatedColor = fCurrColorGame.fRaw;
        }
        else if (fCurrColorGame.fBilinearWeightSum == 0.0f)
        {
            fInterpolatedColor = fPrevColorGame.fRaw;
        }
        if (fPrevColorGame.fBilinearWeightSum == 0 && fCurrColorGame.fBilinearWeightSum == 0)
        {
            fInPaintingWeight = 1.0f;
        }
    }

    {

        FfxFloat32 ofT = 0.5f;

        if (fPrevColorOF.fBilinearWeightSum > 0 && fCurrColorOF.fBilinearWeightSum > 0)
        {
            ofT = 0.5f;
        }
        else if (fPrevColorOF.fBilinearWeightSum > 0)
        {
            ofT = 0;
        } else {
            ofT = 1;
        }

        const FfxFloat32x3 ofColor = ffxLerp(fPrevColorOF.fRaw, fCurrColorOF.fRaw, ofT);

        FfxFloat32 fOF_Sim = NormalizedDot3(fPrevColorOF.fRaw, fCurrColorOF.fRaw);
        FfxFloat32 fGame_Sim = NormalizedDot3(fPrevColorGame.fRaw, fCurrColorGame.fRaw);

        fGame_Sim = ffxLerp(ffxMax(FFX_FRAMEINTERPOLATION_EPSILON, fGame_Sim), 1.0f, ffxSaturate(fDisoccludedFactor));
        FfxFloat32 fGameMvBias = ffxPow(ffxSaturate(fGame_Sim / ffxMax(FFX_FRAMEINTERPOLATION_EPSILON, fOF_Sim)), 1.0f);

        const FfxFloat32 fFrameIndexFactor = FfxFloat32(FrameIndexSinceLastReset() < 10);
        fGameMvBias = ffxLerp(fGameMvBias, 1.0f, fFrameIndexFactor);

        fInterpolatedColor = ffxLerp(ofColor, fInterpolatedColor, ffxSaturate(fGameMvBias));
    }
}

void computeFrameinterpolation(FfxInt32x2 iPxPos)
{
    FfxFloat32x3 fColor            = FfxFloat32x3(0, 0, 0);
    FfxFloat32   fInPaintingWeight = 0.0f;

    if (IsInRect(iPxPos, InterpolationRectBase(), InterpolationRectSize()) == false)
    {
        // outside this rect copy from current backbuffer
        fColor = LoadCurrentBackbuffer(iPxPos);
    }
    else if (FrameIndexSinceLastReset() == 0)
    {
        // if we just reset copy the current back buffer and don't interpolate
        fColor = LoadCurrentBackbuffer(iPxPos);
    }
    else
    {
        computeInterpolatedColor(iPxPos, fColor, fInPaintingWeight);
    }

    StoreFrameinterpolationOutput(FfxInt32x2(iPxPos), FfxFloat32x4(fColor, fInPaintingWeight));
}

#endif  // FFX_FRAMEINTERPOLATION_H
