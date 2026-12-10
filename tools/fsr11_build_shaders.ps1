# Builds src/fsr11_shaders.h: the FSR 3.1.4 upscaler compute passes (AMD FidelityFX SDK v1.1.4, MIT, tag v1.1.4 =
# c6efa6bf, sparse checkout in third_party\ffx114) compiled with fxc for D3D11 (cs_5_0 DXBC), plus the mod's own
# present shader (src/shaders/fsr11_present.hlsl). Run it after changing a shader; the mod's build only uses the header.
#
# fxc fails silently ("compilation failed; no code produced") on paths over 260 characters, so the sources are
# copied to a short %TEMP% folder. Source patches, applied to that copy only (the downloaded tree is untouched):
#   1. accumulate.h: zero-initialise `params` / `data` (fxc error X3508: inout struct not fully initialised).
#   2. FFX_SPD_NO_WAVE_OPERATIONS=1: SPD's groupshared-memory path instead of SM6 QuadReadAcross* (the two pyramids).
#   3. luma_pyramid_pass.hlsl: FARTHEST_DEPTH_MIP1 moved from u8 to u2 (SPD mip 0 is not written by this pass), so
#      every pass fits in u0..u7, the compute UAV limit at D3D11 feature level 11_0.
# Permutation: LDR input (linearised by the mod through an sRGB view), render-size motion vectors without jitter,
# LUT lanczos for reprojection, 32-bit math (no SM6 / FP16 in DXBC). Depth direction: both variants, chosen at runtime.
# Accumulate: with and without the separate RCAS sharpening pass.
$ErrorActionPreference = 'Continue' # fxc writes warnings to stderr
$root = Split-Path $PSScriptRoot -Parent
$src = Join-Path $root 'third_party\ffx114\sdk'
$t = Join-Path $env:TEMP 'rfsr'
$fxc = (Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\*\x64\fxc.exe' | Sort-Object FullName | Select-Object -Last 1).FullName
$vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'

if (Test-Path $t) { Remove-Item -Recurse -Force $t }
New-Item -ItemType Directory $t | Out-Null
Copy-Item -Recurse (Join-Path $src 'include\FidelityFX\gpu') "$t\gpu"
Copy-Item -Recurse (Join-Path $src 'src\backends\dx12\shaders\fsr3upscaler') "$t\pass"
Copy-Item (Join-Path $root 'src\shaders\fsr11_present.hlsl') "$t\present.hlsl"
Copy-Item (Join-Path $root 'tools\fsr11_gen.cpp') "$t\gen.cpp"

function Patch([string]$file, [string]$from, [string]$to) {
    $s = [IO.File]::ReadAllText($file)
    if (-not $s.Contains($from)) { throw "patch target not found in ${file}: $from" }
    [IO.File]::WriteAllText($file, $s.Replace($from, $to))
}
Patch "$t\gpu\fsr3upscaler\ffx_fsr3upscaler_accumulate.h" '    AccumulationPassCommonParams params;' '    AccumulationPassCommonParams params = (AccumulationPassCommonParams)0;'
Patch "$t\gpu\fsr3upscaler\ffx_fsr3upscaler_accumulate.h" '    AccumulationPassData data;' '    AccumulationPassData data = (AccumulationPassData)0;'
Patch "$t\pass\ffx_fsr3upscaler_luma_pyramid_pass.hlsl" '#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_0                2' '#define FSR3UPSCALER_BIND_UAV_SPD_MIPS_LEVEL_0                8'
Patch "$t\pass\ffx_fsr3upscaler_luma_pyramid_pass.hlsl" '#define FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH_MIP1             8' '#define FSR3UPSCALER_BIND_UAV_FARTHEST_DEPTH_MIP1             2'

$base = @('FFX_GPU=1', 'FFX_HLSL=1', 'FFX_HALF=0', 'FFX_SPD_NO_WAVE_OPERATIONS=1',
    'FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0', 'FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0',
    'FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=0', 'FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0',
    'FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2', 'FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=1',
    'FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=0', 'FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1',
    'FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0')

$jobs = @()
foreach ($inv in 1, 0) {
    $sfx = if ($inv) { 'inv' } else { 'std' }
    foreach ($p in 'prepare_inputs', 'luma_pyramid', 'shading_change_pyramid', 'shading_change', 'prepare_reactivity', 'luma_instability') {
        $jobs += @{ sym = "${p}_$sfx"; file = "pass\ffx_fsr3upscaler_${p}_pass.hlsl"; entry = 'CS'; prof = 'cs_5_0'; defs = $base + "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=$inv" + 'FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=0' }
    }
    $jobs += @{ sym = "accumulate_$sfx"; file = 'pass\ffx_fsr3upscaler_accumulate_pass.hlsl'; entry = 'CS'; prof = 'cs_5_0'; defs = $base + "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=$inv" + 'FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=0' }
    $jobs += @{ sym = "accumulate_sharpen_$sfx"; file = 'pass\ffx_fsr3upscaler_accumulate_pass.hlsl'; entry = 'CS'; prof = 'cs_5_0'; defs = $base + "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=$inv" + 'FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=1' }
}
$jobs += @{ sym = 'rcas'; file = 'pass\ffx_fsr3upscaler_rcas_pass.hlsl'; entry = 'CS'; prof = 'cs_5_0'; defs = $base + 'FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=1' + 'FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=1' }
$jobs += @{ sym = 'present_vs'; file = 'present.hlsl'; entry = 'VS'; prof = 'vs_5_0'; defs = @() }
$jobs += @{ sym = 'present_ps'; file = 'present.hlsl'; entry = 'PS'; prof = 'ps_5_0'; defs = @() }

Push-Location $t
$failed = $false
$genArgs = @()
foreach ($j in $jobs) {
    $d = $j.defs | ForEach-Object { '/D', $_ }
    $out = & $fxc /nologo /T $j.prof /E $j.entry /O3 @d /I gpu /I gpu\fsr3upscaler /Fo "$($j.sym).cso" $j.file 2>&1 | ForEach-Object { "$_" }
    if (-not (Test-Path "$($j.sym).cso")) { "FAILED $($j.sym)"; $out | Where-Object { $_ -match 'error' } | Select-Object -First 5; $failed = $true; continue }
    $genArgs += "$($j.sym)=$t\$($j.sym).cso"
}
if ($failed) { Pop-Location; exit 1 }
cmd /c "`"$vcvars`" >nul 2>nul && cl /nologo /O2 /EHsc /W3 gen.cpp /Fe:gen.exe >nul" 2>$null
if (-not (Test-Path gen.exe)) { Pop-Location; "generator build failed"; exit 1 }
$hdr = Join-Path $root 'src\fsr11_shaders.h'
& .\gen.exe $hdr @genArgs
$rc = $LASTEXITCODE
Pop-Location
if ($rc -ne 0) { "generator reported an error"; exit 1 }
"wrote $hdr ({0:N0} bytes)" -f (Get-Item $hdr).Length
