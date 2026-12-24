# Build the optional x64 runtime separately. Keep the SDK and its generated
# headers out of the source tree and cache only the files needed by MSBuild.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
$dest = "$root\build\nrd"
$version = '4.18.0'
$hash = '2d63e5da3f76a00181df9a132a402a8b09997acdef000fad91d1cea2d2d582ae'
# MSBuild can start Windows PowerShell with a module path inherited from
# pwsh, where the Windows PowerShell Get-FileHash command is unavailable.
function Get-NrdSha256([string]$path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $digest = $sha.ComputeHash([IO.File]::ReadAllBytes($path))
        return [BitConverter]::ToString($digest).Replace('-', '')
    } finally {
        $sha.Dispose()
    }
}
$key = Get-NrdSha256 $PSCommandPath
if (!(Test-Path "$dest\stamp") -or (Get-Content "$dest\stamp" -Raw) -ne $key -or
    !(Test-Path "$dest\FusionFix.NRD.dll") -or !(Test-Path "$dest\FusionFix.NRD.LICENSE.txt") -or
    !(Test-Path "$dest\NRD.h") -or !(Test-Path "$dest\NRDDescs.h") -or !(Test-Path "$dest\NRDSettings.h")) {
    $work = Join-Path $env:TEMP ("ff-nrd-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $archive = "$work\nrd.tar.gz"
        curl.exe --fail --silent --show-error --location --retry 3 --output $archive "https://codeload.github.com/NVIDIA-RTX/NRD/tar.gz/refs/tags/v$version"
        if ($LASTEXITCODE) { throw 'Could not download NRD' }
        if ((Get-NrdSha256 $archive) -ne $hash) { throw 'NRD source digest mismatch' }
        tar -xzf $archive -C $work
        if ($LASTEXITCODE) { throw 'Could not extract NRD' }
        $src = "$work\NRD-$version"
        # Keep the SDK's R10G10B10A2 encoding. In 4.18 other encodings
        # reduce RELAX's vector material comparisons to a scalar.
        cmake -S $src -B "$work\obj" -A x64 -DNRD_NORMAL_ENCODING=2 -DNRD_EMBEDS_SPIRV_SHADERS=OFF -DNRD_EMBEDS_DXBC_SHADERS=OFF -DNRD_SUPPORTS_QUAD_INTRINSICS=OFF
        if ($LASTEXITCODE) { throw 'Could not configure NRD' }
        cmake --build "$work\obj" --config Release --target NRD --parallel
        if ($LASTEXITCODE) { throw 'Could not build NRD' }
        New-Item -ItemType Directory -Force -Path $dest | Out-Null
        Copy-Item "$src\Include\*.h" $dest
        Copy-Item "$src\_Bin\Release\NRD.dll" "$dest\FusionFix.NRD.dll"
        Copy-Item "$src\LICENSE.txt" "$dest\FusionFix.NRD.LICENSE.txt"
        Set-Content "$dest\stamp" $key -NoNewline
    } finally {
        Remove-Item -Recurse -Force $work
    }
}
New-Item -ItemType Directory -Force -Path "$root\bin" | Out-Null
Copy-Item "$dest\FusionFix.NRD.*" "$root\bin"
