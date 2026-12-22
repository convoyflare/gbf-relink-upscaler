# Cases for run_motionsharp.cmd. For each upscaler the frames without sharpening are the reference: the frames with
# "Sharpening while moving" must equal the RCAS filter at the expected strength applied to them (test\rcas_check.py).
# FAKE_PAN moves the whole picture by a known number of render pixels per frame (render 540 lines, output 1080: twice that).
param([string]$Dir, [string]$Only = '')
$ErrorActionPreference = 'Stop'
if (-not (Get-CimInstance Win32_VideoController | Where-Object { $_.Name -match 'NVIDIA' })) { Write-Output 'MOTION SHARPENING TESTS: SKIP (no NVIDIA GPU)'; exit 0 }
if (-not $Only) { # one process per upscaler, each in its own folder, at the same time
    $jobs = foreach ($u in 'dlss', 'xess', 'fsr_amd', 'fsr_builtin') {
        $d = Join-Path $Dir $u; New-Item -ItemType Directory -Force $d | Out-Null
        Copy-Item (Join-Path $Dir '*.dll'), (Join-Path $Dir 'fake_game.exe') $d -Force
        $o = Join-Path $Dir "result_$u.txt"
        @{ out = $o; p = Start-Process powershell -NoNewWindow -PassThru -RedirectStandardOutput $o -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Dir `"$d`" -Only $u" }
    }
    $bad = 0
    foreach ($j in $jobs) { $null = $j.p.Handle; $j.p.WaitForExit(); $t = Get-Content $j.out; $t | Where-Object { $_ -notmatch '^PART' }; if ($t -notcontains 'PART: ALL PASSED') { $bad++ } }
    if ($bad) { Write-Output "MOTION SHARPENING TESTS: FAILED ($bad of 4 upscalers)"; exit 1 }
    Write-Output 'MOTION SHARPENING TESTS: ALL PASSED'; exit 0
}
# Built-in FSR: stray pixels, see rcas_check.py. 12 x 12 runs differed in at most 48 pixels (half-moving picture); a border one
# column off gave 461 (median).
$stray = if ($Only -eq 'fsr_builtin') { @('--stray', '100') } else { @() }
$fail = 0
function Invoke-Fake([string]$Name, [string]$Ini, [string]$Pan, [hashtable]$More = @{}) {
    Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') $Ini
    $log = Join-Path $Dir 'relink_hook.log'; if (Test-Path $log) { Remove-Item $log }
    $frames = Join-Path $Dir "frames_$Name"; New-Item -ItemType Directory -Force $frames | Out-Null; Get-ChildItem $frames -Filter *.raw | Remove-Item
    $env:FAKE_ADAPTER = 'NVIDIA'; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = '120'; $env:RELINK_TEST_FIXEDDT = '1'; $env:JIT_OUT = $frames
    Remove-Item Env:FAKE_GHOST, Env:FAKE_GHOST_SHAPE, Env:FAKE_STRIP, Env:FAKE_PAN -ErrorAction SilentlyContinue
    if ($Pan -ne '0') { $env:FAKE_PAN = $Pan }
    Remove-Item Env:FAKE_PAN_HALF, Env:RELINK_TEST_MAXIN -ErrorAction SilentlyContinue
    foreach ($k in $More.Keys) { Set-Item "Env:$k" $More[$k] }
    $p = Start-Process (Join-Path $Dir 'fake_game.exe') -ArgumentList 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir "out_$Name.txt")
    if (-not $p.WaitForExit(120000)) { Stop-Process -Id $p.Id -Force; Write-Host "  FAIL: $Name timeout"; $script:fail++ }
    $t = if (Test-Path $log) { Get-Content $log -Raw } else { '' }
    Copy-Item $log (Join-Path $Dir "log_$Name.txt") -ErrorAction SilentlyContinue
    if ($t -notmatch [regex]::Escape('[game exited normally]') -or $t -match 'exception 0x') { Write-Host "  FAIL: $Name did not run cleanly"; $script:fail++ }
    return @{ frames = $frames; log = $t }
}
$ups = @(
    @('dlss', "[upscaler]`r`nmode=dlss`r`ndlss_quality=performance`r`ndlss_sharpening={0}`r`nmoving_sharpening={1}`r`n"),
    @('xess', "[upscaler]`r`nmode=xess`r`nmoving_sharpening={1}`r`n[xess]`r`nquality=balanced`r`nsharpening={0}`r`n"),
    @('fsr_amd', "[upscaler]`r`nmode=fsr`r`nmoving_sharpening={1}`r`n[fsr]`r`nquality=performance`r`nbackend=amd_runtime`r`nsharpening={0}`r`n"),
    @('fsr_builtin', "[upscaler]`r`nmode=fsr`r`nmoving_sharpening={1}`r`n[fsr]`r`nquality=performance`r`nbackend=builtin`r`nsharpening={0}`r`n"))
# render px per frame, still %, moving %: still picture; fast (all "moving"); in between
$cases = @(@('0', 60, 0), @('4', 60, 0), @('4', 0, 80), @('1.5', 20, 100))
foreach ($u in $ups | Where-Object { $_[0] -eq $Only }) {
    $ref = @{}
    foreach ($c in $cases) {
        $n = "$($u[0])_pan$($c[0])_$($c[1])_$($c[2])"
        Write-Output "################ $n"
        if (-not $ref[$c[0]]) { $ref[$c[0]] = (Invoke-Fake "$($u[0])_pan$($c[0])_ref" ($u[1] -f 0, -1) $c[0]).frames }
        $r = Invoke-Fake $n ($u[1] -f $c[1], $c[2]) $c[0]
        if ($r.log -notmatch "sharpening while moving: on, $($c[1])% still, $($c[2])% moving") { Write-Output '  FAIL: not switched on'; $fail++; continue }
        & python -I (Join-Path $PSScriptRoot 'rcas_check.py') $ref[$c[0]] $r.frames $c[1] $c[2] ([double]$c[0] * 2) @stray
        if ($LASTEXITCODE -ne 0) { $fail++ } else { Write-Output '  PASS' }
    }
}
# Half the picture moves (right half: 8 px, from render column 480 on, one column earlier through the 3x3 maximum: output
# column 958 = 318 in the crop). Automatic resolution with inputs at the largest size: the motion fills only the top-left
# quarter of its texture, so a wrong position would move that border.
$auto = "auto_resolution=1`r`nauto_target_fps=60`r`nauto_min_percent=50`r`nauto_max_percent=50`r`n"
foreach ($h in @(@('dlss_half', $ups[0][1], @{}), @('fsr_builtin_half', $ups[3][1], @{}),
                 @('dlss_half_auto', ($ups[0][1] -replace 'mode=dlss', "mode=dlss`r`n$auto"), @{ RELINK_TEST_MAXIN = '1' }),
                 @('fsr_amd_half_auto', ($ups[2][1] -replace 'mode=fsr', "mode=fsr`r`n$auto"), @{ RELINK_TEST_MAXIN = '1' })) | Where-Object { $_[0] -match "^${Only}_half" }) {
    Write-Output "################ $($h[0])"
    $more = $h[2].Clone(); $more['FAKE_PAN_HALF'] = '1'
    $a = Invoke-Fake "$($h[0])_ref" ($h[1] -f 0, -1) '4' $more
    $r = Invoke-Fake $h[0] ($h[1] -f 80, 0) '4' $more
    if ($r.log -notmatch 'sharpening while moving: on, 80% still, 0% moving') { Write-Output '  FAIL: not switched on'; $fail++; continue }
    if ($more.ContainsKey('RELINK_TEST_MAXIN') -and $r.log -notmatch 'input textures 1920x1080') { Write-Output '  FAIL: inputs not at the largest size'; $fail++ }
    & python -I (Join-Path $PSScriptRoot 'rcas_check.py') $a.frames $r.frames 80 0 8 318 @stray
    if ($LASTEXITCODE -ne 0) { $fail++ } else { Write-Output '  PASS' }
}
Remove-Item Env:FAKE_PAN_HALF, Env:RELINK_TEST_MAXIN -ErrorAction SilentlyContinue
Remove-Item Env:RELINK_TEST_FIXEDDT, Env:FAKE_ADAPTER, Env:FAKE_PRESENT_SYNC, Env:RELINK_TEST_FRAMES, Env:JIT_OUT, Env:FAKE_PAN -ErrorAction SilentlyContinue
if ($fail) { Write-Output "PART: $fail FAILED"; exit 1 }
Write-Output 'PART: ALL PASSED'
exit 0
