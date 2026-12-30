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
$scriptTime = [IO.File]::GetLastWriteTimeUtc($PSCommandPath)

# Variants share an entry file. Walk its quoted includes once, including
# conditional includes, and leave unrelated shader families in the build cache.
function Get-ShaderInputTime([string]$source) {
    $latest = $scriptTime
    $seen = @{}
    $files = New-Object 'System.Collections.Generic.Stack[string]'
    $files.Push($source)
    while ($files.Count) {
        $path = [IO.Path]::GetFullPath($files.Pop())
        if ($seen.ContainsKey($path)) { continue }
        $seen[$path] = $true
        # Let DXC diagnose missing includes and resolve macro includes.
        if (![IO.File]::Exists($path)) { return [DateTime]::MaxValue }
        $time = [IO.File]::GetLastWriteTimeUtc($path)
        if ($time -gt $latest) { $latest = $time }
        $text = [IO.File]::ReadAllText($path)
        foreach ($directive in [regex]::Matches($text, '(?m)^\s*#\s*include\b([^\r\n]*)')) {
            $include = $directive.Groups[1].Value.Trim()
            if ($include -eq '<cmath>') { continue } # C++ side of the shared headers
            if ($include -match '^"([^"]+)"') {
                $files.Push([IO.Path]::Combine([IO.Path]::GetDirectoryName($path),$Matches[1]))
            } else {
                return [DateTime]::MaxValue
            }
        }
    }
    return $latest
}

$shaders = @(
    @("cs_6_5", "ReduceTexture",       "-O3",                          "DxrReduceTextureShader",      "dxr_ReduceTexture.h",       "dxrmips.hlsl"),
    @("cs_6_5", "Skin",                "-O3",                          "DxrSkinShader",               "dxr_Skin.h",                "dxrskin.hlsl"),
    @("cs_6_5", "Faces",               "-O3",                          "DxrFacesShader",              "dxr_Faces.h",               "dxrskin.hlsl"),
    @("cs_6_5", "Scatter",             "-O3",                          "DxrScatterShader",            "dxr_Scatter.h",             "dxrscatter.hlsl"),
    @("cs_6_5", "GatherInstances",     "-O3",                          "DxrGatherInstancesShader",    "dxr_GatherInstances.h",     "dxrskin.hlsl"),
    @("cs_6_5", "ResetTiles",          "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=1",                          "DxrResetTilesShader",         "dxr_ResetTiles.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "Classify",            "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=1",                          "DxrClassifyShader",           "dxr_Classify.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "TileArgs",            "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=1",                          "DxrTileArgsShader",           "dxr_TileArgs.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=2",                          "DxrTraceShader",              "dxr_Trace.h",               "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=2 -D DXR_DIRECT_TRACE=1",    "DxrDirectTraceShader",        "dxr_DirectTrace.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "TraceSorted",         "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=2",                          "DxrTraceSortedShader",        "dxr_TraceSorted.h",         "dxrreflections.hlsl"),
    @("cs_6_5", "BuildLightGrid",      "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=0",                          "DxrBuildLightGridShader",     "dxr_BuildLightGrid.h",      "dxrreflections.hlsl"),
    @("cs_6_5", "Trace",               "-O1 -enable-16bit-types -D DXR_STAGE_LEVEL=2 -D DXR_COMPACT_TRACE=1",   "DxrCompactTraceShader",       "dxr_CompactTrace.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "FillReflection",      "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=3",                          "DxrFillReflectionShader",     "dxr_FillReflection.h",      "dxrreflections.hlsl"),
    @("cs_6_5", "Temporal",            "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=3",                          "DxrTemporalShader",           "dxr_Temporal.h",            "dxrreflections.hlsl"),
    @("cs_6_5", "Filter",              "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=3",                          "DxrFilterShader",             "dxr_Filter.h",              "dxrreflections.hlsl"),
    @("cs_6_5", "TraceGlass",          "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=0",                          "DxrTraceGlassShader",         "dxr_TraceGlass.h",          "dxrreflections.hlsl"),
    @("cs_6_0", "PrepareInputs",       "-O3",                                                                   "PrepareInputsShader",         "PrepareInputs.h",           "upscaleinputs.hlsl"),
    @("cs_6_0", "ShadowMotion",        "-O3",                                                                   "ShadowMotionShader",          "ShadowMotion.h",            "upscaleinputs.hlsl"),
    @("cs_6_0", "ShadowMotion",        "-O3 -D STORE_SHADOW_INPUTS=1",                                          "StoreShadowMotionShader",     "StoreShadowMotion.h",       "upscaleinputs.hlsl"),
    @("cs_6_0", "SpatialFallback",     "-O3",                                                                   "SpatialFallbackShader",       "SpatialFallback.h",         "upscaleinputs.hlsl"),
    @("cs_6_0", "NrProxyExposure",     "-O3",                                                                   "NrProxyExposureShader",       "NrProxyExposure.h",         "nrproxy.hlsl"),
    @("cs_6_0", "NrProxyEncode",       "-O3",                                                                   "NrProxyEncodeShader",         "NrProxyEncode.h",           "nrproxy.hlsl"),
    @("cs_6_0", "NrProxyDecode",       "-O3",                                                                   "NrProxyDecodeShader",         "NrProxyDecode.h",           "nrproxy.hlsl"),
    @("cs_6_5", "UpdateProbes",        "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=0 -D DXR_OPAQUE_SHADOWS=1",     "DxrUpdateProbesShader",       "dxr_UpdateProbes.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "IntegrateFog",        "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=5 -D DXR_OPAQUE_SHADOWS=1",     "DxrIntegrateFogShader",       "dxr_IntegrateFog.h",        "dxrreflections.hlsl"),
    @("cs_6_5", "ClassifyWater",       "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrClassifyWaterShader",      "dxr_ClassifyWater.h",       "dxrreflections.hlsl"),
    @("cs_6_5", "TraceWater",          "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrTraceWaterShader",         "dxr_TraceWater.h",          "dxrreflections.hlsl"),
    @("cs_6_5", "TraceSunShadows",     "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrTraceSunShadowsShader",    "dxr_TraceSunShadows.h",     "dxrreflections.hlsl"),
    @("cs_6_5", "TraceLocalShadows",   "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrTraceLocalShadowsShader",  "dxr_TraceLocalShadows.h",   "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeLighting",       "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrNoBounceLightingShader",   "dxr_NoBounceLighting.h",    "dxrreflections.hlsl"),
    @("cs_6_5", "TraceDiffuseHits",    "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7",                          "DxrTraceDiffuseHitsShader",   "dxr_TraceDiffuseHits.h",    "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeLighting",       "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7 -D DEFERRED_DIFFUSE=1",    "DxrShadeLightingShader",      "dxr_ShadeLighting.h",       "dxrreflections.hlsl"),
    @("cs_6_5", "ShadeLighting",       "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=7 -D DEFERRED_DIFFUSE=1 -D DXR_NRD_DIFFUSE=1", "DxrNrdShadeLightingShader", "dxr_NrdShadeLighting.h", "dxrreflections.hlsl"),
    @("cs_6_5", "ResolveLighting",     "-O3 -enable-16bit-types -D DXR_STAGE_LEVEL=8",                          "DxrResolveLightingShader",    "dxr_ResolveLighting.h",     "dxrreflections.hlsl")
)

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$pending = New-Object System.Collections.Generic.List[object]
$skipped = 0
$sourceTimes = @{}

foreach ($s in $shaders) {
    $outPath = Join-Path $buildDir $s[4]
    if (!$sourceTimes.ContainsKey($s[5])) {
        $sourceTimes[$s[5]] = Get-ShaderInputTime (Join-Path $helperDir $s[5])
    }
    if ([IO.File]::Exists($outPath) -and [IO.File]::GetLastWriteTimeUtc($outPath) -ge $sourceTimes[$s[5]]) {
        $skipped++
        continue
    }
    $pending.Add($s)
}

$maxJobs = [Math]::Max(2, [Environment]::ProcessorCount)
$running = New-Object System.Collections.Generic.List[object]
$failed = $false
$idx = 0

while ((-not $failed -and $idx -lt $pending.Count) -or $running.Count -gt 0) {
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
        $running.Add([PSCustomObject]@{ Proc = $proc; Name = $s[3]; Output = $outPath; Started = $sw.Elapsed.TotalSeconds; StdOut = $proc.StandardOutput.ReadToEndAsync(); StdErr = $proc.StandardError.ReadToEndAsync() })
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
                # A partially written header must not look current on retry.
                [IO.File]::Delete($item.Output)
                Write-Error "DXC failed for $($item.Name) (exit $($item.Proc.ExitCode))" -ErrorAction Continue
                $failed = $true
            }
            $duration = $sw.Elapsed.TotalSeconds - $item.Started
            if ($duration -ge 5) { Write-Host ("DXC {0}: {1:F1}s" -f $item.Name, $duration) }
            $item.Proc.Dispose()
            $running.RemoveAt($r)
        }
    }
}

$sw.Stop()
if ($failed) { exit 1 }
Write-Host ("DXC shaders: {0} compiled, {1} up-to-date in {2:F1}s ({3} workers)" -f $pending.Count, $skipped, $sw.Elapsed.TotalSeconds, $maxJobs)
