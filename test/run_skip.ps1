# Cases for run_skip.cmd. Every case runs fake_game.exe and reads the counters of the last status line in the log:
#   same_*   the same scene with the setting off and on: the upscaled pictures must be equal (test\skip_check.py)
#   fail_*   every 50th frame the upscaler or its capture fails: that frame must show the current scene, not an old one
#   lost     the game's upscale pass is missed: after 3 times nothing is left out any more
#   gives_up the same after 3 frames the upscaler failed on
#   order    the game's recording patterns (TUP recorded first, on another context, in a later list)
#   sizes / switch / dies   render size and upscaler changes while running; an upscaler that stops working
#   default  no key in the ini: nothing is left out, nothing is logged
param([string]$Dir, [string]$Only = '')
$ErrorActionPreference = 'Stop'
$fail = 0; $py = Join-Path $PSScriptRoot 'skip_check.py'
function Run-Fake([string]$Name, [string]$Ini, [string]$Mode, [int]$Frames, [hashtable]$Env) {
    Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') $Ini
    $log = Join-Path $Dir 'relink_hook.log'; if (Test-Path $log) { Remove-Item $log }
    foreach ($k in 'RELINK_TEST_SKIPFAIL', 'RELINK_TEST_NATIVE', 'RELINK_TEST_BENCH', 'FAKE_DYN', 'FAKE_PAN', 'JIT_OUT') { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
    $env:FAKE_ADAPTER = 'NVIDIA'; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = "$Frames"; $env:RELINK_TEST_FIXEDDT = '1'
    foreach ($k in $Env.Keys) { Set-Item "Env:$k" $Env[$k] }
    if ($Mode -eq 'jit') { $env:FAKE_PAN = '3'; $out = Join-Path $Dir $Name; New-Item -ItemType Directory -Force $out | Out-Null; Get-ChildItem $out -Filter *.raw | Remove-Item; $env:JIT_OUT = $out }
    $p = Start-Process -FilePath (Join-Path $Dir 'fake_game.exe') -ArgumentList $Mode -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir "out_$Name.txt")
    if (-not $p.WaitForExit(240000)) { Stop-Process -Id $p.Id -Force; Bad 'timeout' }
    $text = Get-Content $log -Raw; Copy-Item $log (Join-Path $Dir "log_$Name.txt")
    if ($text -notmatch [regex]::Escape('[game exited normally]') -or $text -match 'exception 0x') { Bad 'game did not exit normally' }
    if ($text -match 'plain scaling FAILED') { Bad 'fallback picture failed' }
    return $text
}
function Bad([string]$Why) { Write-Host "  FAIL: $Why"; $script:fail++ }
function Counters([string]$Text) { # TAA left out, TUP left out, fallback pictures, TUP missed
    $m = [regex]::Matches($Text, 'skip_game_passes: TAA left out (\d+), TUP left out (\d+), fallback pictures (\d+), TUP missed (\d+)')
    if (-not $m.Count) { return @(0, 0, 0, 0) }
    $g = $m[$m.Count - 1].Groups; $v = 1..4 | ForEach-Object { [int]$g[$_].Value }
    Write-Host "  TAA left out $($v[0]), TUP left out $($v[1]), fallback pictures $($v[2]), TUP missed $($v[3])"
    return $v
}
function Images([string]$Kind, [string]$A, [string]$B) { python $py $Kind (Join-Path $Dir $A) (Join-Path $Dir $B) | Write-Host; if ($LASTEXITCODE) { Bad 'pictures' } }
function Want([string]$Name) { if ($Only -and $Name -notmatch $Only) { return $false }; Write-Host "################ $Name"; return $true }

$dlss = "[upscaler]`r`nmode=dlss`r`ndlss_quality=performance`r`nskip_game_passes={0}`r`n"
$ups = [ordered]@{ dlss = $dlss
    fsr_builtin = "[upscaler]`r`nmode=fsr`r`nskip_game_passes={0}`r`n[fsr]`r`nquality=performance`r`nbackend=builtin`r`n"
    fsr_amd = "[upscaler]`r`nmode=fsr`r`nskip_game_passes={0}`r`n[fsr]`r`nquality=performance`r`nbackend=amd_runtime`r`n"
    xess = "[upscaler]`r`nmode=xess`r`nskip_game_passes={0}`r`n[xess]`r`nquality=balanced`r`n" }
foreach ($u in $ups.Keys) { if (Want "same_$u") {
    $null = Run-Fake "off_$u" ($ups[$u] -f 0) 'jit' 200 @{}
    $null = Run-Fake "off2_$u" ($ups[$u] -f 0) 'jit' 200 @{}
    $c = Counters (Run-Fake "on_$u" ($ups[$u] -f 1) 'jit' 200 @{})
    if ($c[0] -lt 100 -or $c[0] -ne $c[1] -or $c[2] -or $c[3]) { Bad 'counters' }
    Write-Host '  off against off:'; Images 'info' "off_$u" "off2_$u"
    Write-Host '  off against on:'; Images 'same' "off_$u" "on_$u"
} }
if (Want 'same_native') { # as at 100 % render scale: the upscaler writes into the TAA output, only the TAA draw is left out
    $null = Run-Fake 'off_native' ($dlss -f 0) 'jit' 200 @{ RELINK_TEST_NATIVE = '1' }
    $c = Counters (Run-Fake 'on_native' ($dlss -f 1) 'jit' 200 @{ RELINK_TEST_NATIVE = '1' })
    if ($c[0] -lt 100 -or $c[1] -or $c[2] -or $c[3]) { Bad 'counters' }
    Images 'same' 'off_native' 'on_native'
}
foreach ($f in 'run', 'capture') { if (Want "fail_$f") {
    $null = Run-Fake "ref_$f" ($dlss -f 0) 'jit' 125 @{}
    $c = Counters (Run-Fake "fail_$f" ($dlss -f 1) 'jit' 125 @{ RELINK_TEST_SKIPFAIL = $f })
    if ($c[0] -lt 40 -or $c[2] -ne 1 -or $c[3]) { Bad 'counters' }
    Images 'fallback' "ref_$f" "fail_$f"
} }
if (Want 'lost') {
    $t = Run-Fake 'lost' ($dlss -f 1) 'dlss' 600 @{ RELINK_TEST_SKIPFAIL = 'tup' }; $c = Counters $t
    if ($c[3] -ne 3 -or $t -notmatch 'missed 3 times' -or $t -notmatch 'TUP missed 3 \(given up\)') { Bad 'did not give up' }
}
if (Want 'gives_up') {
    $t = Run-Fake 'gives_up' ($dlss -f 1) 'dlss' 600 @{ RELINK_TEST_SKIPFAIL = 'run' }; $c = Counters $t
    if ($c[0] -gt 200 -or $c[2] -ne 3 -or $c[3] -or $t -notmatch 'failed on 3 frames' -or $t -notmatch '\(given up\)') { Bad 'did not give up' }
}
if (Want 'order') {
    $t = Run-Fake 'order' ($dlss -f 1) 'dlss' 600 @{}; $c = Counters $t
    if ($c[0] -lt 500 -or $c[0] -ne $c[1] -or $c[2] -or $c[3]) { Bad 'counters' }
    if ($t -notmatch 'run without capture 0, failed 0, cut failures 0') { Bad 'marker counters' }
}
if (Want 'sizes') { $c = Counters (Run-Fake 'sizes' ($ups['fsr_builtin'] -f 1) 'dlss' 720 @{ FAKE_DYN = '1' }); if ($c[0] -lt 250 -or $c[0] -gt 400 -or $c[0] -ne $c[1] -or $c[3]) { Bad 'counters' } }
if (Want 'dies') { # DLSS refuses the new size and is switched off for good: a few plain pictures, then the game's TAA
    $c = Counters (Run-Fake 'dies' ($dlss -f 1) 'dlss' 300 @{ FAKE_DYN = '1' }); if ($c[0] -lt 40 -or $c[2] -ne 5 -or $c[3]) { Bad 'counters' }
}
if (Want 'switch') { # benchmark sequence: game TAA, DLSS, FSR, XeSS in turn, 2 s each
    $t = Run-Fake 'switch' ($dlss -f 1) 'dlss' 6000 @{ RELINK_TEST_BENCH = '2'; FAKE_PRESENT_SYNC = '1' }; $c = Counters $t
    if ($c[0] -lt 200 -or $c[3]) { Bad 'counters' }
    if ($t -notmatch 'plain scaling shown instead') { Bad 'no fallback picture after a switch to the game''s TAA' }
}
if (Want 'default') {
    $t = Run-Fake 'default' "[upscaler]`r`nmode=dlss`r`ndlss_quality=performance`r`n" 'dlss' 200 @{}
    if ($t -match 'skip_game_passes') { Bad 'the setting acts without its key' }
    if ((Get-Content (Join-Path $Dir 'relink_hook.ini') -Raw) -notmatch 'dlss_quality=performance[\s\S]*skip_game_passes=0') { Bad 'ini not carried over' }
}
if ($fail) { Write-Host "run_skip: $fail FAILED"; exit 1 }
Write-Host 'run_skip: ALL PASSED'
