# Cases for run_autores.cmd: automatic resolution and the Shift+F9 benchmark on the fake game (jit mode, NVIDIA GPU).
# FAKE_DYN=1 changes the render size (viewport) every 120 frames: 960x540, 768x432, 640x360. RELINK_TEST_MAXIN=1 tells
# the mod the largest render size is 2x the input (the fake game's output, 1920x1080), as the engine's output size does in game.
param([string]$Dir)
$ErrorActionPreference = 'Stop'
$fail = 0
$nv = 'NVIDIA'
function Run-Case([string]$Name, [string]$Ini, [hashtable]$Env, [string[]]$Expect, [string[]]$Forbid, [string]$Frames = '400', [string]$Out = '') {
    Write-Host "################ $Name"
    Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') $Ini
    $log = Join-Path $Dir 'relink_hook.log'
    if (Test-Path $log) { Remove-Item $log }
    Remove-Item (Join-Path $Dir 'relink_bench.txt') -ErrorAction SilentlyContinue
    foreach ($k in 'FAKE_DYN', 'RELINK_TEST_MAXIN', 'RELINK_TEST_BENCH', 'JIT_OUT', 'FAKE_GHOST', 'FAKE_GHOST_SHAPE', 'FAKE_PAN', 'FAKE_STRIP', 'RELINK_TEST_CARDLOAD') { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
    $env:FAKE_ADAPTER = $nv; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = $Frames
    foreach ($k in $Env.Keys) { Set-Item "Env:$k" $Env[$k] }
    if ($Out) { New-Item -ItemType Directory -Force $Out | Out-Null; Get-ChildItem $Out -Filter *.raw | Remove-Item; $env:JIT_OUT = $Out }
    $p = Start-Process -FilePath (Join-Path $Dir 'fake_game.exe') -ArgumentList 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir "out_$Name.txt")
    $ok = $true
    if (-not $p.WaitForExit(240000)) { Stop-Process -Id $p.Id -Force; Write-Host '  FAIL: timeout'; $ok = $false }
    $text = if (Test-Path $log) { Get-Content $log -Raw } else { '' }
    Copy-Item $log (Join-Path $Dir "log_$Name.txt") -ErrorAction SilentlyContinue
    if ($text -notmatch [regex]::Escape('[game exited normally]')) { Write-Host '  FAIL: game did not exit normally'; $ok = $false }
    if ($text -match 'exception 0x') { Write-Host '  FAIL: exception in log'; $ok = $false }
    foreach ($e in $Expect) { if ($text -notmatch $e) { Write-Host "  FAIL: missing /$e/"; $ok = $false } }
    foreach ($f in $Forbid) { if ($text -cmatch $f) { Write-Host "  FAIL: found /$f/"; $ok = $false } }
    if ($ok) { Write-Host '  PASS' } else { $script:fail++ }
    return $text
}
function Count([string]$Text, [string]$Re) { return ([regex]::Matches($Text, $Re)).Count }
$bad = @('(DLSS|FSR|XeSS|automatic resolution)[^\r\n]*(failed|could not|unavailable)', 'unexpected (colour|output)')

$dl = "[upscaler]`r`nmode=dlss`r`ndlss_quality=quality`r`n"
$auto = "auto_resolution=1`r`nauto_target_fps=60`r`nauto_min_percent=33`r`n" # the fake game goes down to 33 %
# 1. DLSS, automatic, size changing: inputs at the largest size, one feature for all sizes
# (DLSS accepts 50..100 % in one feature: the fake game's 40 % and 33 % frames must be skipped, not evaluated)
$t = Run-Case 'dlss_auto_dyn' ($dl + $auto) @{ FAKE_DYN = '1'; RELINK_TEST_MAXIN = '1' } @('DLSS: input textures 1920x1080 .*largest size for automatic resolution', 'automatic resolution: 0\.0% -> ', 'DLSS: feature created 1920x1080 -> 1920x1080', 'DLSS: automatic resolution uses quality 2 \(accepts 960\.\.1920', 'DLSS: render size (768x432|640x360) outside the automatic-resolution range') $bad '600'
$n = Count $t 'DLSS: feature created'; Write-Host "  DLSS features created: $n"
# (GPU frame time is checked in the bench case: here most frames are skipped on purpose)
if ($n -ne 1) { Write-Host '  FAIL: expected exactly one'; $fail++ }
# 2. DLSS, automatic off, same run: the old behaviour (input textures at the game's size). The fake game shrinks only the
#    viewport, so 40 % falls outside the Quality feature's range and DLSS fails as in v20.4; in the game the textures
#    change size with the render size and the feature is re-created instead.
$t = Run-Case 'dlss_manual_dyn' $dl @{ FAKE_DYN = '1'; RELINK_TEST_MAXIN = '1' } @('DLSS: input textures 960x540', 'DLSS: feature created 960x540 -> 1920x1080') @('largest size for automatic', 'automatic resolution: ') '600'
# 3. FSR (AMD runtime), automatic, size changing: one context at the largest size
$fa = "[upscaler]`r`nmode=fsr`r`n$auto[fsr]`r`nquality=quality`r`nbackend=amd_runtime`r`n"
$t = Run-Case 'fsr_amd_auto_dyn' $fa @{ FAKE_DYN = '1'; RELINK_TEST_MAXIN = '1' } @('FSR: shared input textures 1920x1080 .*largest size', 'FSR: context created 1920x1080 -> 1920x1080') $bad '600'
$n = Count $t 'FSR: context created'; Write-Host "  FSR contexts created: $n"
if ($n -ne 1) { Write-Host '  FAIL: expected exactly one'; $fail++ }
# 4. FSR built-in, automatic, size changing: runs (it reads the game's textures directly; sized by them)
$fb = "[upscaler]`r`nmode=fsr`r`n$auto[fsr]`r`nquality=quality`r`nbackend=builtin`r`n"
$null = Run-Case 'fsr_builtin_auto_dyn' $fb @{ FAKE_DYN = '1'; RELINK_TEST_MAXIN = '1' } @('automatic resolution: 0\.0% -> ') $bad '600'
# 4b. Target left on automatic: the display's refresh rate, but never above the game's own limit of 120 (needs a display above 120 Hz to prove anything)
$null = Run-Case 'dlss_auto_target' ($dl + "auto_resolution=1`r`nauto_target_fps=0`r`nauto_min_percent=50`r`n") @{ RELINK_TEST_MAXIN = '1' } @('automatic resolution: 0\.0% -> [^\r\n]*target (\d\d|1[01]\d|120) fps') $bad '300'
# 4c. How busy the card is comes from Windows (cardload.cpp): on both cards (AMD's have two 3D engines), and without an answer it goes on
$ask = 'automatic resolution: Windows says how busy the graphics card is \((\d) 3D engines?, now \d+%\)'
$slow = @{ RELINK_TEST_MAXIN = '1'; FAKE_PRESENT_SYNC = '1' }
$t = Run-Case 'load_nvidia' ($dl + $auto) $slow @($ask) ($bad + @('Windows does not say')) '400'
if (Get-CimInstance Win32_VideoController | Where-Object { $_.Name -match 'AMD' }) {
    $nv = 'AMD'
    $t = Run-Case 'load_amd' $fb $slow @($ask) ($bad + @('Windows does not say')) '400'
    if ($t -match $ask) { Write-Host "  3D engines on the AMD card: $($Matches[1])" }
}
$nv = 'NVIDIA'
$null = Run-Case 'load_no_answer' ($dl + $auto) ($slow + @{ RELINK_TEST_CARDLOAD = '0' }) @('Windows does not say how busy', 'automatic resolution: 0\.0% -> ') ($bad + @('Windows says how busy')) '400'
# 5. XeSS, automatic, size changing: one context at the largest size, and every step evaluated in it (more in run_xess.py)
$xa = "[upscaler]`r`nmode=xess`r`n$auto[xess]`r`nquality=performance`r`n"
$t = Run-Case 'xess_auto_dyn' $xa @{ FAKE_DYN = '1'; RELINK_TEST_MAXIN = '1' } @('XeSS: shared input textures 1920x1080 .*largest size', 'automatic resolution: 0\.0% -> ', 'XeSS: automatic resolution uses the quality setting Ultra Performance') ($bad + @('XeSS: render size', 'frame skipped')) '600'
$n = Count $t 'XeSS: context created'; Write-Host "  XeSS contexts created: $n"
if ($n -ne 1) { Write-Host '  FAIL: expected exactly one'; $fail++ }
# 6. Image check: DLSS, AMD FSR and XeSS from the largest-size inputs vs. the normal path (same fake scene, fixed size)
$py = Join-Path $PSScriptRoot 'jit_psnr.py'
foreach ($c in @(@('img_dlss_manual', $dl, @{}), @('img_dlss_auto', ($dl + $auto), @{ RELINK_TEST_MAXIN = '1' }),
                 @('img_fsr_manual', "[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=amd_runtime`r`n", @{}),
                 @('img_fsr_auto', $fa, @{ RELINK_TEST_MAXIN = '1' }),
                 @('img_xess_manual', "[upscaler]`r`nmode=xess`r`n[xess]`r`nquality=balanced`r`n", @{}),
                 @('img_xess_auto', $xa, @{ RELINK_TEST_MAXIN = '1' }))) {
    $o = Join-Path $Dir $c[0]
    $null = Run-Case $c[0] $c[1] $c[2] @() $bad '400' $o
    & python -I $py $o 25 any-shift
    if ($LASTEXITCODE -ne 0) { $fail++ }
}
# 6b. FSR "Reduce ghosting" (shading-change scale): the value reaches both FSR paths (AMD runtime accepts it, the
#     built-in port logs it) and the image still matches. No-regression checks only: the fake scene is static, so they
#     do not show whether the setting reduces ghosting.
foreach ($c in @(@('img_fsr_amd_ghost3', 'amd_runtime', @('FSR: reduce ghosting: shading-change scale 8 \(ok\)')),
                 @('img_fsr_builtin_ghost0', 'builtin', @()),
                 @('img_fsr_builtin_ghost3', 'builtin', @('FSR \(built-in\): reduce ghosting: shading-change scale 8')))) {
    $g = if ($c[0] -match 'ghost3') { '3' } else { '0' }
    $o = Join-Path $Dir $c[0]
    $null = Run-Case $c[0] "[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=$($c[1])`r`nreduce_ghosting=$g`r`n" @{} $c[2] $bad '400' $o
    & python -I $py $o 25 any-shift
    if ($LASTEXITCODE -ne 0) { $fail++ }
}
# 7. Benchmark (Shift+F9) with 1 s stretches: all six modes, three rounds, summary file
$t = Run-Case 'bench' ($dl + $auto) @{ RELINK_TEST_BENCH = '1'; FAKE_PRESENT_SYNC = '1'; RELINK_TEST_MAXIN = '1' } @('benchmark: start, 6 modes x 3 rounds', 'benchmark: done, written to relink_bench.txt', 'benchmark summary: XeSS Quality', 'benchmark summary: menu setting') $bad '2600'
$n = Count $t 'benchmark: round \d, '; Write-Host "  stretches logged: $n"
if ($n -ne 18) { Write-Host '  FAIL: expected 18'; $fail++ }
$b = Join-Path $Dir 'relink_bench.txt'
if (Test-Path $b) { Get-Content $b | ForEach-Object { Write-Host "  | $_" } } else { Write-Host '  FAIL: no relink_bench.txt'; $fail++ }
# 7b. DLSS size ranges for other screens (ultrawide, above 4K), from NGX
$t = Run-Case 'dlss_ranges' $dl @{ RELINK_TEST_DLSSRANGES = '1' } @('DLSS range test: 7680x4320') @() '60'
[regex]::Matches($t, 'DLSS range test: [^\r\n]*') | ForEach-Object { Write-Host ('  ' + $_.Value) }
# 8. Settings file: a v20.4 ini without the new keys keeps its settings; the keys are written with defaults on save
Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') "[menu]`r`nmenu_key=home`r`n[upscaler]`r`nmode=dlss`r`ndlss_quality=performance`r`n"
$t = Run-Case 'ini_v204' (Get-Content (Join-Path $Dir 'relink_hook.ini') -Raw) @{} @('menu key: Home', 'dlss_quality=performance') ($bad + @('automatic resolution: ')) '200'
if ($fail) { Write-Output "AUTORES TESTS: $fail FAILED"; exit 1 } else { Write-Output 'AUTORES TESTS: ALL PASSED'; exit 0 }
