param(
    [string]$SdkDir = ""
)
$ErrorActionPreference = "Stop"

$dxc = "dxc.exe"
if ($SdkDir) {
    $candidates = Get-ChildItem -Path (Join-Path $SdkDir "bin") -Directory -Filter "10.*" -ErrorAction SilentlyContinue | Sort-Object Name -Descending
    foreach ($dir in $candidates) {
        $probe = Join-Path $dir.FullName "x64\dxc.exe"
        if (Test-Path $probe) { $dxc = $probe; break }
    }
}

$helperDir = (Resolve-Path "..\source\helper").Path
$buildDir = (Resolve-Path "..\build").Path
$newestSrc = (Get-ChildItem -Path $helperDir -Include *.hlsl,*.hlsli,compile_shaders.ps1 -Recurse | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum

# Embed the offline vector noise table for both replay and live cameras.
# Keep the helper independent of the current directory and loose assets.
$noise = Get-Item (Join-Path $helperDir "camera_stbn.rg8")
$noiseHeader = Join-Path $buildDir "dxr_CameraNoise.h"
if ($noise.Length -ne 131072) { throw "Expected a 32x32x64 RG8 camera noise volume" }
if (!(Test-Path $noiseHeader) -or (Get-Item $noiseHeader).LastWriteTime -lt $noise.LastWriteTime -or
    (Get-Item $noiseHeader).LastWriteTime -lt (Get-Item $PSCommandPath).LastWriteTime) {
    $data = [IO.File]::ReadAllBytes($noise.FullName)
    $text = New-Object Text.StringBuilder
    [void]$text.AppendLine("inline constexpr unsigned char DxrCameraNoise[] = {")
    for ($i = 0; $i -lt $data.Length; $i += 32) {
        [void]$text.AppendLine("0x" + [BitConverter]::ToString($data, $i, 32).Replace("-", ",0x") + ",")
    }
    [void]$text.AppendLine("};")
    [IO.File]::WriteAllText($noiseHeader, $text.ToString(), [Text.Encoding]::ASCII)
}

$shaders = @(
    @("cs_6_5", "ReduceTexture",       "-O3",                          "DxrReduceTextureShader",      "dxr_ReduceTexture.h",       "dxrmips.hlsl"),
    @("cs_6_5", "Skin",                "-O3",                          "DxrSkinShader",               "dxr_Skin.h",                "dxrskin.hlsl"),
    @("cs_6_5", "Faces",               "-O3",                          "DxrFacesShader",              "dxr_Faces.h",               "dxrskin.hlsl"),
    @("cs_6_5", "GatherInstances",     "-O3",                          "DxrGatherInstancesShader",    "dxr_GatherInstances.h",     "dxrskin.hlsl"),
    @("cs_6_5", "ResetTiles",          "-O3",                          "DxrResetTilesShader",         "dxr_ResetTiles.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "Classify",            "-O3",                          "DxrClassifyShader",           "dxr_Classify.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "TileArgs",            "-O3",                          "DxrTileArgsShader",           "dxr_TileArgs.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O3",                          "DxrTraceShader",              "dxr_Trace.h",               "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O3 -D DXR_DIRECT_TRACE=1",    "DxrDirectTraceShader",        "dxr_DirectTrace.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "TraceSorted",         "-O3",                          "DxrTraceSortedShader",        "dxr_TraceSorted.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "BuildLightGrid",      "-O3",                          "DxrBuildLightGridShader",     "dxr_BuildLightGrid.h",      "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O1 -D DXR_COMPACT_TRACE=1",   "DxrCompactTraceShader",       "dxr_CompactTrace.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "FillReflection",      "-O3",                          "DxrFillReflectionShader",     "dxr_FillReflection.h",      "dxrreflections.hlsl"),
    @("cs_6_5", "Temporal",            "-O3",                          "DxrTemporalShader",           "dxr_Temporal.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "Filter",              "-O3",                          "DxrFilterShader",             "dxr_Filter.h",              "dxrreflections.hlsl"),
    @("cs_6_5", "TraceGlass",          "-O3",                          "DxrTraceGlassShader",         "dxr_TraceGlass.h",          "dxrreflections.hlsl"),
    @("cs_6_0", "PrepareInputs",       "-O3",                          "PrepareInputsShader",         "PrepareInputs.h",           "upscaleinputs.hlsl"),
    @("cs_6_0", "SpatialFallback",     "-O3",                          "SpatialFallbackShader",       "SpatialFallback.h",         "upscaleinputs.hlsl"),
    @("cs_6_5", "UpdateProbes",        "-O3",                          "DxrUpdateProbesShader",       "dxr_UpdateProbes.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "IntegrateFog",        "-O3 -enable-16bit-types",      "DxrIntegrateFogShader",       "dxr_IntegrateFog.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "ClassifyWater",       "-O3",                          "DxrClassifyWaterShader",      "dxr_ClassifyWater.h",       "dxrreflections.hlsl"),
    @("cs_6_5", "TraceWater",          "-O3",                          "DxrTraceWaterShader",         "dxr_TraceWater.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "TraceLighting",       "-O3 -enable-16bit-types",      "DxrTraceLightingShader",      "dxr_TraceLighting.h",       "dxrreflections.hlsl"),
    @("cs_6_5", "TraceDiffuseHits",    "-O3 -enable-16bit-types",      "DxrTraceDiffuseHitsShader",   "dxr_TraceDiffuseHits.h",    "dxrreflections.hlsl"),
    @("cs_6_5", "TraceLighting",       "-O3 -enable-16bit-types -D DEFERRED_DIFFUSE=1", "DxrShadeLightingShader", "dxr_ShadeLighting.h", "dxrreflections.hlsl"),
    @("cs_6_5", "ResolveLighting",     "-O3 -enable-16bit-types",      "DxrResolveLightingShader",    "dxr_ResolveLighting.h",     "dxrreflections.hlsl"),
    @("cs_6_5", "TraceScene",          "-O3",                          "DxrTraceSceneShader",         "dxr_TraceScene.h",          "dxrreflections.hlsl"),
    @("cs_6_0", "BuildRasterHiZ",      "-O3",                          "DxrBuildRasterHiZShader",     "dxr_BuildRasterHiZ.h",      "dxrraster.hlsl"),
    @("cs_6_0", "CullScene",           "-O3",                          "DxrCullSceneShader",          "dxr_CullScene.h",           "dxrraster.hlsl"),
    @("cs_6_0", "CullCasters",         "-O3",                          "DxrCullCastersShader",        "dxr_CullCasters.h",         "dxrraster.hlsl"),
    @("vs_6_0", "CasterVS",            "-O3",                          "DxrCasterVSShader",           "dxr_CasterVS.h",            "dxrraster.hlsl"),
    @("ps_6_0", "CasterPS",            "-O3",                          "DxrCasterPSShader",           "dxr_CasterPS.h",            "dxrraster.hlsl"),
    @("vs_6_0", "RasterVS",            "-O3",                          "DxrRasterVSShader",           "dxr_RasterVS.h",            "dxrraster.hlsl"),
    @("ps_6_0", "RasterPS",            "-O3",                          "DxrRasterPSShader",           "dxr_RasterPS.h",            "dxrraster.hlsl"),
    @("vs_6_0", "FarHorizonVS",        "-O3",                          "DxrFarHorizonVSShader",       "dxr_FarHorizonVS.h",        "dxrraster.hlsl"),
    @("ps_6_0", "FarHorizonPS",        "-O3",                          "DxrFarHorizonPSShader",       "dxr_FarHorizonPS.h",        "dxrraster.hlsl"),
    @("cs_6_5", "ResolveVisibility",   "-O3 -D DXR_RASTER=1",          "DxrResolveVisibilityShader",  "dxr_ResolveVisibility.h",   "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRaster", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_QUEUE_SUN=1", "DxrShadeQueuedSunShader", "dxr_ShadeQueuedSun.h", "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRaster", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_QUEUE_SUN=1 -D DXR_PT_PRIMARY=1", "DxrShadePtSunShader", "dxr_ShadePtSun.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceSolarQueue", "-O3 -enable-16bit-types -D DXR_RASTER=1", "DxrTraceSolarQueueShader", "dxr_TraceSolarQueue.h", "dxrreflections.hlsl"),
    @("cs_6_5", "IntersectFirst", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=0 -D DXR_SPLIT_FIRST=1 -D DXR_FAST_DIFFUSE=1", "DxrIntersectFirstDiffuseShader", "dxr_IntersectFirstDiffuse.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=0 -D DXR_SPLIT_FIRST=1 -D DXR_FAST_DIFFUSE=1", "DxrShadeFirstDiffuseShader", "dxr_ShadeFirstDiffuse.h", "dxrreflections.hlsl"),
    @("cs_6_5", "IntersectFirst", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=1 -D DXR_SPLIT_FIRST=1", "DxrIntersectFirstGlossyShader", "dxr_IntersectFirstGlossy.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=1 -D DXR_SPLIT_FIRST=1", "DxrShadeFirstGlossyShader", "dxr_ShadeFirstGlossy.h", "dxrreflections.hlsl"),
    @("cs_6_5", "IntersectSecond", "-O3 -enable-16bit-types -D DXR_RASTER=1", "DxrIntersectSecondShader", "dxr_IntersectSecond.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceContinuation", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_CONTINUATION=1 -D DXR_SPLIT_SECOND=1", "DxrShadeSecondShader", "dxr_ShadeSecond.h", "dxrreflections.hlsl"),
    @("cs_6_5", "IntersectRasterFilm", "-O3 -enable-16bit-types -D DXR_RASTER=1", "DxrIntersectRasterFilmShader", "dxr_IntersectRasterFilm.h", "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRasterFilm", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SPLIT_FILM=1", "DxrResolveRasterFilmShader", "dxr_ResolveRasterFilm.h", "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRaster",         "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrShadeRasterShader",        "dxr_ShadeRaster.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRasterWater",    "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrShadeRasterWaterShader",   "dxr_ShadeRasterWater.h",    "dxrreflections.hlsl"),
    @("cs_6_5", "TraceRasterBounce",   "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrTraceRasterBounceShader",  "dxr_TraceRasterBounce.h",   "dxrreflections.hlsl"),
    @("cs_6_5", "ClassifyRasterBounce","-O3 -enable-16bit-types -D DXR_RASTER=1", "DxrClassifyRasterBounceShader", "dxr_ClassifyRasterBounce.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce","-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=0", "DxrDiffuseRasterBounceShader", "dxr_DiffuseRasterBounce.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce","-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=0 -D DXR_FAST_DIFFUSE=1", "DxrFastDiffuseRasterBounceShader", "dxr_FastDiffuseRasterBounce.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce","-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=1", "DxrGlossyRasterBounceShader",  "dxr_GlossyRasterBounce.h",  "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_WAVEFRONT=1 -D DXR_COMPACT_KIND=0", "DxrWaveDiffuseShader", "dxr_WaveDiffuse.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_WAVEFRONT=1 -D DXR_COMPACT_KIND=0 -D DXR_FAST_DIFFUSE=1", "DxrFastWaveDiffuseShader", "dxr_FastWaveDiffuse.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceCompactedBounce", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_WAVEFRONT=1 -D DXR_COMPACT_KIND=1", "DxrWaveGlossyShader", "dxr_WaveGlossy.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceContinuation", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_CONTINUATION=1", "DxrWaveSecondShader", "dxr_WaveSecond.h", "dxrreflections.hlsl"),
    @("cs_6_5", "TraceContinuation", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_CONTINUATION=2", "DxrWaveThirdShader", "dxr_WaveThird.h", "dxrreflections.hlsl"),
    @("cs_6_5", "BinBillboards", "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_BIN_BILLBOARDS=1", "DxrBinBillboardsShader", "dxr_BinBillboards.h", "dxrreflections.hlsl"),
    @("cs_6_5", "AccumulateRaster",     "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrAccumulateRasterShader",    "dxr_AccumulateRaster.h",     "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeRasterFilm",     "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrShadeRasterFilmShader",     "dxr_ShadeRasterFilm.h",      "dxrreflections.hlsl"),
    @("cs_6_5", "ResolveRasterOptics", "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrResolveRasterOpticsShader", "dxr_ResolveRasterOptics.h", "dxrreflections.hlsl"),
    @("cs_6_5", "CompositeRaster",     "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrCompositeRasterShader",    "dxr_CompositeRaster.h",     "dxrreflections.hlsl"),
    @("cs_6_5", "FilterRaster",        "-O3 -enable-16bit-types -D DXR_RASTER=1",          "DxrFilterRasterShader",       "dxr_FilterRaster.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "FilterRaster",        "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_FILTER_WIDE=1",  "DxrFilterRasterWideShader",  "dxr_FilterRasterWide.h",  "dxrreflections.hlsl"),
    @("cs_6_5", "FilterRaster",        "-O3 -enable-16bit-types -D DXR_RASTER=1 -D DXR_FILTER_FINAL=1", "DxrFilterRasterFinalShader", "dxr_FilterRasterFinal.h", "dxrreflections.hlsl"),
    @("cs_6_5", "PostFxRaster",        "-O3 -D DXR_RASTER=1",          "DxrPostFxExtractShader",      "dxr_PostFxExtract.h",       "dxrreflections.hlsl"),
    @("cs_6_5", "PostFxRaster",        "-O3 -D DXR_RASTER=1 -D DXR_POSTFX_COMBINE=1", "DxrPostFxCombineShader", "dxr_PostFxCombine.h", "dxrreflections.hlsl"),
    @("cs_6_5", "BuildCloudVolume",    "-O3 -D DXR_RASTER=1",          "DxrCloudVolumeShader",        "dxr_CloudVolume.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "UpdateSkyCloudLut",   "-O3 -D DXR_RASTER=1",          "DxrSkyCloudLutShader",        "dxr_SkyCloudLut.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "RenderClouds",        "-O3 -D DXR_RASTER=1",          "DxrRenderCloudsShader",       "dxr_RenderClouds.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "PrepareNrd",          "-O3 -D DXR_RASTER=1",          "DxrPrepareNrdShader",         "dxr_PrepareNrd.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "ResolveNrd",          "-O3 -D DXR_RASTER=1",          "DxrResolveNrdShader",         "dxr_ResolveNrd.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "ResolveNrd",          "-O3 -D DXR_RASTER=1 -D DXR_NRD_RAW=1", "DxrResolveRawNrdShader", "dxr_ResolveRawNrd.h",   "dxrreflections.hlsl")
)

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$pending = New-Object System.Collections.Generic.List[object]
$skipped = 0

foreach ($s in $shaders) {
    $outPath = Join-Path $buildDir $s[4]
    if ((Test-Path $outPath) -and ((Get-Item $outPath).LastWriteTimeUtc -ge $newestSrc)) {
        $skipped++
        continue
    }
    $pending.Add($s)
}

$maxJobs = [Math]::Max(2, [Environment]::ProcessorCount)
$running = New-Object System.Collections.Generic.List[object]
$failed = $false
$idx = 0

while ($idx -lt $pending.Count -or $running.Count -gt 0) {
    while ($idx -lt $pending.Count -and $running.Count -lt $maxJobs -and -not $failed) {
        $s = $pending[$idx++]
        $outPath = Join-Path $buildDir $s[4]
        $srcPath = Join-Path $helperDir $s[5]
        $argStr = "-nologo -T $($s[0]) -E $($s[1]) $($s[2]) -WX -Vn $($s[3]) -Fh `"$outPath`" `"$srcPath`""
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $dxc
        $psi.Arguments = $argStr
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true
        $proc = [System.Diagnostics.Process]::Start($psi)
        $running.Add([PSCustomObject]@{ Proc = $proc; Name = $s[3]; StdOut = $proc.StandardOutput.ReadToEndAsync(); StdErr = $proc.StandardError.ReadToEndAsync() })
    }
    Start-Sleep -Milliseconds 30
    for ($r = $running.Count - 1; $r -ge 0; $r--) {
        $item = $running[$r]
        if ($item.Proc.HasExited) {
            $out = $item.StdOut.GetAwaiter().GetResult()
            $err = $item.StdErr.GetAwaiter().GetResult()
            if ($out) { Write-Host $out.TrimEnd() }
            if ($err) { Write-Host $err.TrimEnd() }
            if ($item.Proc.ExitCode -ne 0) {
                Write-Error "DXC failed for $($item.Name) (exit $($item.Proc.ExitCode))"
                $failed = $true
            }
            $item.Proc.Dispose()
            $running.RemoveAt($r)
        }
    }
}

$sw.Stop()
if ($failed) { exit 1 }
Write-Host ("DXC shaders: {0} compiled, {1} up-to-date in {2:F1}s ({3} workers)" -f $pending.Count, $skipped, $sw.Elapsed.TotalSeconds, $maxJobs)
