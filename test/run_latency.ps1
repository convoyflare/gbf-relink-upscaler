# Cases for run_latency.cmd. Each case writes relink_hook.ini, runs fake_game.exe jit (no vsync, 400 frames) and
# checks relink_hook.log: the expected lines must be there, the forbidden ones must not, and the measured frame time at
# frame 300 must be within 6% of the limit when a limit is set.
param([string]$Dir, [string]$Only = '', [string]$Build = 'bin\dev') # -Only <regex>: run just the cases whose name matches (image checks need their frames)
$ErrorActionPreference = 'Stop'
$env:TEST_HIDDEN = '0' # this measures: with a window that is really shown, like all the numbers so far
$fail = 0; $ran = 0
$hasAmd = [bool](Get-CimInstance Win32_VideoController | Where-Object { $_.Name -match 'Radeon' })
$hasNv = [bool](Get-CimInstance Win32_VideoController | Where-Object { $_.Name -match 'NVIDIA' })

function Run-Case([string]$Name, [string]$Ini, [string]$Adapter, [string[]]$Expect, [string[]]$Forbid, [int]$Cap, [string]$Frames = '') {
    if ($Only -and $Name -notmatch $Only) { return '' }
    $script:ran++
    Write-Host "################ $Name"
    Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') $Ini
    $log = Join-Path $Dir 'relink_hook.log'
    if (Test-Path $log) { Remove-Item $log }
    $env:FAKE_ADAPTER = $Adapter; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = '400'
    Remove-Item Env:FAKE_GHOST, Env:FAKE_GHOST_SHAPE, Env:FAKE_PAN, Env:FAKE_STRIP -ErrorAction SilentlyContinue # ghosting-test only
    if ($Frames) { New-Item -ItemType Directory -Force $Frames | Out-Null; Get-ChildItem $Frames -Filter *.raw | Remove-Item; $env:JIT_OUT = $Frames } else { Remove-Item Env:JIT_OUT -ErrorAction SilentlyContinue }
    $p = Start-Process -FilePath (Join-Path $Dir 'fake_game.exe') -ArgumentList 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru `
         -RedirectStandardOutput (Join-Path $Dir "out_$Name.txt")
    $ok = $true
    if (-not $p.WaitForExit(120000)) { Stop-Process -Id $p.Id -Force; Write-Host '  FAIL: timeout'; $ok = $false }
    $text = if (Test-Path $log) { Get-Content $log -Raw } else { '' }
    Copy-Item $log (Join-Path $Dir "log_$Name.txt") -ErrorAction SilentlyContinue
    if ($text -notmatch [regex]::Escape('[game exited normally]')) { Write-Host '  FAIL: game did not exit normally'; $ok = $false }
    if ($text -match 'exception 0x') { Write-Host '  FAIL: exception in log'; $ok = $false }
    foreach ($e in $Expect) { if ($text -notmatch $e) { Write-Host "  FAIL: missing /$e/"; $ok = $false } }
    foreach ($f in $Forbid) { if ($text -match $f) { Write-Host "  FAIL: found /$f/"; $ok = $false } }
    $m = [regex]::Match($text, 'frame pacing: ([0-9.]+) ms per frame \(([0-9.]+) fps\), upscaler ([0-9.]+) ms GPU, limit (\d+) \(([^)]+)\)')
    if (-not $m.Success) { Write-Host '  FAIL: no frame pacing line'; $ok = $false }
    else {
        $ms = [double]$m.Groups[1].Value
        Write-Host ("  pacing {0} ms ({1} fps), upscaler {2} ms GPU, limiter {3}" -f $m.Groups[1].Value, $m.Groups[2].Value, $m.Groups[3].Value, $m.Groups[5].Value)
        if ($Cap -gt 0) {
            $want = 1000.0 / $Cap
            if ([math]::Abs($ms - $want) / $want -gt 0.06) { Write-Host ("  FAIL: frame time {0:N2} ms, limit wants {1:N2} ms" -f $ms, $want); $ok = $false }
        }
        if ([double]$m.Groups[3].Value -le 0) { Write-Host '  FAIL: upscaler GPU time not measured'; $ok = $false }
    }
    if ($ok) { Write-Host '  PASS' } else { $script:fail++ }
    return $text
}

$base = "[upscaler]`r`nmode=auto`r`ndlss_quality=performance`r`n"
if ($hasNv) {
    # FAKE_ADAPTER=NVIDIA: adapter 0 can be an integrated GPU (monitor on it, laptops)
    $nv = 'NVIDIA'
    $null = Run-Case 'nv_nolimit' ($base + "[latency]`r`nfps_limit=0`r`nreflex=off`r`n") $nv @('upscaler automatic: using DLSS') @('Reflex: SetSleepMode', 'frame limit \d+ fps') 0
    $null = Run-Case 'nv_cpu90' ($base + "[latency]`r`nfps_limit=90`r`nreflex=off`r`n") $nv @('frame limit 90 fps via CPU timer') @('Reflex: SetSleepMode', 'coarse timer') 90
    $null = Run-Case 'nv_reflex90' ($base + "[latency]`r`nfps_limit=90`r`nreflex=on`r`n") $nv `
        @('Reflex: NVAPI ready', 'SetSleepMode\(low-latency 1, boost 0, min interval 11111 us\) -> 0', 'Reflex: driver status: low-latency on', 'frame limit 90 fps via Reflex', 'Reflex: latency markers on', 'Reflex: driver latency report, frame \d+') @('refused', 'NvAPI_D3D_Sleep ->', 'SetLatencyMarker\(type') 90
    $null = Run-Case 'nv_boost' ($base + "[latency]`r`nfps_limit=0`r`nreflex=boost`r`n") $nv `
        @('SetSleepMode\(low-latency 1, boost 1, min interval 0 us\) -> 0', 'Reflex: driver status: low-latency on') @('refused', 'NvAPI_D3D_Sleep ->', 'frame limit \d+ fps') 0
    # NVIDIA Smooth Motion (two presents per game frame, back to back): the CPU limit counts the frames shown, so 90 =
    # the game's frames at 45; Reflex gets the plain limit, since the driver counts Smooth Motion's frames itself (measured
    # in the game; not here, where the second frame is the test program's own); without the layer (test switch off) the same presents are ordinary frames
    $env:FAKE_FRAMEGEN = '1'; $env:RELINK_TEST_FRAMEGEN = '1'
    if ($Build -eq 'bin') { Write-Host 'Smooth Motion cases: SKIP (their switch exists only in the developer build)' } else {
    $null = Run-Case 'nv_smoothmotion_cpu90' ($base + "[latency]`r`nfps_limit=90`r`nreflex=off`r`n") $nv @('Smooth Motion: 2 frames shown per game frame', 'Smooth Motion shows twice as many') @('Smooth Motion: 1 frame shown') 45
    # 50: with V-Sync forced in the NVIDIA settings, two presents per game frame cannot pass half the refresh rate
    $null = Run-Case 'nv_smoothmotion_reflex50' ($base + "[latency]`r`nfps_limit=50`r`nreflex=on`r`n") $nv @('Smooth Motion: 2 frames shown per game frame', 'min interval 20000 us\) -> 0') @('refused', 'NvAPI_D3D_Sleep ->', 'SetLatencyMarker\(type') 50
    # started with the wrong one of the two frames taken for the added one: must be put right
    $env:RELINK_TEST_FGFLIP = '1'
    $null = Run-Case 'nv_smoothmotion_flip' ($base + "[latency]`r`nfps_limit=90`r`nreflex=off`r`n") $nv @('order of the two frames corrected') @('Smooth Motion: 1 frame shown') 45
    Remove-Item Env:RELINK_TEST_FGFLIP
    }
    Remove-Item Env:RELINK_TEST_FRAMEGEN
    $null = Run-Case 'nv_two_presents_no_layer' ($base + "[latency]`r`nfps_limit=90`r`nreflex=off`r`n") $nv @('frame limit 90 fps via CPU timer') @('Smooth Motion') 90
    Remove-Item Env:FAKE_FRAMEGEN
    # upscaler GPU readout: must be a real number for each kind of backend (a timer that reads ~0 is a bug: it happened
    # with the built-in FSR port, whose ClearState cancelled the outer timestamps)
    $null = Run-Case 'nv_gpu_dlss' ($base + "[latency]`r`nfps_limit=0`r`n") $nv @('upscaler (?!0\.0\d)\d+\.\d\d ms GPU') @() 0
    $null = Run-Case 'nv_gpu_builtin' ("[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=builtin`r`n[latency]`r`nfps_limit=0`r`n") $nv `
        @('FSR: backend built-in', 'upscaler (?!0\.0\d)\d+\.\d\d ms GPU') @() 0
    $null = Run-Case 'nv_gpu_amdrt' ("[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=amd_runtime`r`n[latency]`r`nfps_limit=0`r`n") $nv `
        @('FSR: context created', 'upscaler (?!0\.0\d)\d+\.\d\d ms GPU') @() 0
    # sharpening: the frames themselves are checked against a reference of the filter (test\rcas_check.py, needs NumPy)
    $off = Join-Path $Dir 'frames_sharp0'; $on = Join-Path $Dir 'frames_sharp60'
    $null = Run-Case 'nv_sharp0' ($base + "dlss_sharpening=0`r`n[latency]`r`nfps_limit=0`r`n") $nv @('DLSS: sharpening off') @('sharpening on') 0 $off
    $null = Run-Case 'nv_sharp60' ($base + "dlss_sharpening=60`r`n[latency]`r`nfps_limit=0`r`n") $nv @('DLSS: sharpening on, 60%', 'DLSS: sharpening texture') @('sharpening off') 0 $on
    $hasNumpy = $false
    if (Get-Command python -ErrorAction SilentlyContinue) { & python -I -c "import numpy" 2>$null; $hasNumpy = ($LASTEXITCODE -eq 0) }
    # Intel XeSS (D3D12 runtime through the same D3D11 <-> D3D12 bridge as the AMD FSR runtime): runs, is timed,
    # lines up with the exact test pattern like DLSS does, and its sharpening is the same RCAS filter
    $xIni = "[upscaler]`r`nmode=xess`r`n[xess]`r`nquality=balanced`r`n"
    $xf0 = Join-Path $Dir 'frames_xess0'; $xf60 = Join-Path $Dir 'frames_xess60'; $dl = Join-Path $Dir 'frames_dlss_perf'
    $null = Run-Case 'nv_xess' ($xIni + "sharpening=0`r`n[latency]`r`nfps_limit=0`r`n") $nv `
        @('XeSS: libxess.dll signed by Intel Corporation', 'XeSS: context created for 1920x1080, quality Balanced', 'XeSS: sharpening off', 'XeSS: GPU time \d+\.\d\d ms', 'upscaler (?!0\.0\d)\d+\.\d\d ms GPU') @('XeSS: .*(failed|not used|not available)') 0 $xf0
    $null = Run-Case 'nv_xess_sharp60' ($xIni + "sharpening=60`r`n[latency]`r`nfps_limit=0`r`n") $nv `
        @('XeSS: sharpening on, 60%', 'XeSS: sharpening texture') @('XeSS: .*(failed|not used|not available)') 0 $xf60
    $null = Run-Case 'nv_dlss_frames' ($base + "[latency]`r`nfps_limit=0`r`n") $nv @('upscaler automatic: using DLSS') @() 0 $dl
    $null = Run-Case 'nv_xess_custom' ("[upscaler]`r`nmode=xess`r`n[xess]`r`nquality=custom`r`ncustom_percent=40`r`n[latency]`r`nfps_limit=0`r`n") $nv `
        @('XeSS: context created for 1920x1080, quality') @('XeSS: .*(failed|not used|not available)', 'outside every XeSS quality range') 0
    if ($Only) { Write-Output 'image checks: SKIP (-Only)' }
    elseif ($hasNumpy) {
        # they only read the saved frames, so they run at the same time
        # DLSS: its output sits 1/4 output pixel up-left of the exact pattern in this harness (known, reported only)
        $checks = foreach ($c in @(@('nv_sharpen_image', 'rcas_check.py', $off, $on, '60'), @('nv_xess_sharpen_image', 'rcas_check.py', $xf0, $xf60, '60'),
                                   @('nv_dlss_image', 'jit_psnr.py', $dl, '25', 'any-shift'), @('nv_xess_image', 'jit_psnr.py', $xf0, '25', 'exact'))) {
            $o = Join-Path $Dir "out_$($c[0]).txt"
            $q = ($c[1..($c.Count - 1)] | Select-Object -Skip 1 | ForEach-Object { "`"$_`"" }) -join ' '
            $pr = Start-Process python -ArgumentList "-I `"$(Join-Path $PSScriptRoot $c[1])`" $q" -NoNewWindow -PassThru -RedirectStandardOutput $o
            $null = $pr.Handle # keeps the exit code readable
            @{ n = $c[0]; o = $o; p = $pr }
        }
        foreach ($k in $checks) {
            $k.p.WaitForExit()
            Write-Output "################ $($k.n)"; Get-Content $k.o
            if ($k.p.ExitCode -ne 0) { Write-Output '  FAIL'; $fail++ } else { Write-Output '  PASS' }
        }
    } else { Write-Output 'image checks: SKIP (Python with NumPy not found)' }
} else { Write-Output 'no NVIDIA GPU: NVIDIA cases skipped' }
if ($hasAmd) {
    $amdIni = $base + "[latency]`r`nfps_limit=45`r`nantilag2=0`r`n"
    $null = Run-Case 'amd_cpu45' $amdIni 'Radeon' @('frame limit 45 fps via CPU timer') @('Reflex:', 'Anti-Lag 2: on') 45
    # Anti-Lag 2: when the driver offers it, it must switch on and take over the limit; otherwise SKIP (not a failure)
    $t = Run-Case 'amd_antilag45' ($amdIni -replace 'antilag2=0', 'antilag2=1') 'Radeon' @('upscaler automatic: using FSR', 'Anti-Lag 2: (available|not available)') @('Reflex:') 45
    if ($t -match 'Anti-Lag 2: available') {
        if ($t -notmatch 'Anti-Lag 2: on' -or $t -notmatch 'frame limit 45 fps via Anti-Lag 2') { Write-Output '  FAIL: Anti-Lag 2 available but not switched on / not limiting'; $fail++ }
    } else { Write-Output '  Anti-Lag 2: SKIP (this GPU or driver does not offer it; the CPU limiter took over as designed)' }
    if ($Only) { Write-Output '  (filtered run: messages above and below only count for cases that ran)' }
    # XeSS on an AMD GPU (test program only): runs where the GPU has DP4a; otherwise it must fail cleanly (logged reason)
    $t = Run-Case 'amd_xess' ("[upscaler]`r`nmode=xess`r`n[xess]`r`nquality=balanced`r`n[latency]`r`nfps_limit=0`r`n") 'Radeon' @('XeSS: (context created|not available)') @() 0
    if ($t -match 'XeSS: context created') { Write-Output '  XeSS ran on the AMD GPU' } else { Write-Output '  XeSS: not available on this AMD GPU (clean fallback to the game TAA)' }
} else { Write-Output 'no AMD GPU: AMD cases skipped' }
Remove-Item Env:FAKE_ADAPTER, Env:FAKE_PRESENT_SYNC, Env:RELINK_TEST_FRAMES, Env:JIT_OUT -ErrorAction SilentlyContinue
if ($fail) { Write-Output "LATENCY TESTS: $fail FAILED"; exit 1 }
if (-not $ran) { Write-Output "LATENCY TESTS: no case ran (name filter '$Only', GPUs)"; exit 1 }
if ($Only) { Write-Output "LATENCY TESTS: $ran cases matching '$Only' PASSED, the others did not run"; exit 0 }
Write-Output 'LATENCY TESTS: ALL PASSED'
exit 0
