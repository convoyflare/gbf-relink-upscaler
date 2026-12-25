# Cases for run_ghost.cmd: how much trail each upscaler leaves behind an object that has no motion vectors (particles,
# effects; not the game's damage numbers, which are drawn after the upscaler), and whether FSR's "Reduce ghosting"
# (shading-change scale) shortens it.
# Every case runs twice, with the object (FAKE_GHOST=<speed>) and without it, then test\ghost_trail.py compares them.
# Groups: a 48x48 solid square at 4 and 12 render px per frame on a still background; a 16x24 digit-like outline at
# 2 px per frame; the square at 4 px per frame over a background scrolling 1 px per frame with correct motion vectors.
# Measurement only: it fails on crashes or missing log lines, not on the trail values.
# RELINK_TEST_ONLY=<regex> runs just the cases whose name matches: with a folder of its own for each part (-Dir), the
# parts can run side by side (all of it one after the other takes ten minutes).
param([string]$Dir)
$ErrorActionPreference = 'Stop'
$env:TEST_HIDDEN = '0' # this measures: with a window that is really shown, like all the numbers so far
$fail = 0
$frames = '400'; $only = "$env:RELINK_TEST_ONLY"
function Run-One([string]$Name, [string]$Ini, [hashtable]$Env, [string[]]$Expect) {
    Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') $Ini
    $log = Join-Path $Dir 'relink_hook.log'
    if (Test-Path $log) { Remove-Item $log }
    foreach ($k in 'FAKE_DYN', 'RELINK_TEST_MAXIN', 'RELINK_TEST_BENCH', 'JIT_OUT', 'FAKE_GHOST', 'FAKE_GHOST_SHAPE', 'FAKE_PAN', 'FAKE_STRIP', 'FAKE_NOJIT') { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
    $env:FAKE_ADAPTER = 'NVIDIA'; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = $frames
    foreach ($k in $Env.Keys) { Set-Item "Env:$k" $Env[$k] }
    $out = Join-Path $Dir $Name
    New-Item -ItemType Directory -Force $out | Out-Null; Get-ChildItem $out -Filter *.raw | Remove-Item; $env:JIT_OUT = $out
    $p = Start-Process -FilePath (Join-Path $Dir 'fake_game.exe') -ArgumentList 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir "out_$Name.txt")
    $ok = $true
    if (-not $p.WaitForExit(240000)) { Stop-Process -Id $p.Id -Force; Write-Host "  $Name FAIL: timeout"; $ok = $false }
    $text = if (Test-Path $log) { Get-Content $log -Raw } else { '' }
    Copy-Item $log (Join-Path $Dir "log_$Name.txt") -ErrorAction SilentlyContinue
    if ($text -notmatch [regex]::Escape('[game exited normally]')) { Write-Host "  $Name FAIL: game did not exit normally"; $ok = $false }
    if ($text -match 'exception 0x') { Write-Host "  $Name FAIL: exception in log"; $ok = $false }
    if ($text -cmatch '(DLSS|FSR|XeSS)[^\r\n]*(failed|could not|unavailable)') { Write-Host "  $Name FAIL: upscaler error in log"; $ok = $false }
    foreach ($e in $Expect) { if ($text -notmatch $e) { Write-Host "  $Name FAIL: missing /$e/"; $ok = $false } }
    if (-not $ok) { $script:fail++ }
    return $out
}
function Fsr([string]$Backend, [int]$G) { return "[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=$Backend`r`nsharpening=0`r`nreduce_ghosting=$G`r`n" }
$cases = @(
    @('fsr_builtin_off',  (Fsr 'builtin' 0), @('FSR \(built-in\)')),
    @('fsr_builtin_low',  (Fsr 'builtin' 1), @('FSR \(built-in\): reduce ghosting: shading-change scale 2')),
    @('fsr_builtin_med',  (Fsr 'builtin' 2), @('FSR \(built-in\): reduce ghosting: shading-change scale 4')),
    @('fsr_builtin_high', (Fsr 'builtin' 3), @('FSR \(built-in\): reduce ghosting: shading-change scale 8')),
    @('fsr_amd_off',      (Fsr 'amd_runtime' 0), @('FSR: context created')),
    @('fsr_amd_high',     (Fsr 'amd_runtime' 3), @('FSR: reduce ghosting: shading-change scale 8 \(ok\)')),
    @('dlss',             "[upscaler]`r`nmode=dlss`r`ndlss_quality=performance`r`n", @('DLSS: feature created')),
    @('xess',             "[upscaler]`r`nmode=xess`r`n[xess]`r`nquality=performance`r`n", @('XeSS: context created'))
)
$py = Join-Path $PSScriptRoot 'ghost_trail.py'
$all = @('fsr_builtin_off', 'fsr_builtin_low', 'fsr_builtin_med', 'fsr_builtin_high', 'fsr_amd_off', 'fsr_amd_high', 'dlss', 'xess')
$main = @('fsr_builtin_off', 'fsr_builtin_high', 'fsr_amd_off', 'fsr_amd_high', 'dlss', 'xess')
$groups = @(
    @('solid square, 4 px/frame, still background', '4', 'solid', '0', $all),
    @('solid square, 12 px/frame, still background', '12', 'solid', '0', $all),
    @('digit-like outline 16x24, 2 px/frame, still background', '2', 'glyph', '0', $main),
    @('solid square, 4 px/frame, background scrolling 1 px/frame', '4', 'solid', '1', $main)
)
foreach ($g in $groups) {
    Write-Host "################ $($g[0])"
    $tag = "s$($g[1])_$($g[2])_p$($g[3])"
    $env1 = @{ FAKE_GHOST = $g[1]; FAKE_STRIP = '1' }; $env0 = @{ FAKE_STRIP = '1' }
    if ($g[2] -eq 'glyph') { $env1.FAKE_GHOST_SHAPE = 'glyph' }
    if ($g[3] -ne '0') { $env1.FAKE_PAN = $g[3]; $env0.FAKE_PAN = $g[3] }
    $pairs = @()
    foreach ($c in $cases) {
        if ($g[4] -notcontains $c[0] -or $c[0] -notmatch $only) { continue }
        $o = Run-One "$($c[0])_$tag" $c[1] $env1 $c[2]
        $r = Run-One "$($c[0])_${tag}_ref" $c[1] $env0 $c[2]
        $pairs += "$($c[0])=$o,$r"
    }
    if (-not $pairs.Count) { continue }
    & python -I $py $g[1] $frames $g[2] $g[3] @pairs
    if ($LASTEXITCODE -ne 0) { $fail++ }
}
if ($fail) { Write-Host "GHOST TESTS: $fail FAILED"; exit 1 }
Write-Host 'GHOST TESTS: ALL RAN'
exit 0
