# Cases for run_framegen.cmd (see there). Every case must exit normally, without an exception, whatever fails inside.
param([string]$Dir, [string]$Only = '')
$ErrorActionPreference = 'Stop'
$fail = 0
$testEnv = 'FAKE_GAMESC', 'FAKE_HUD', 'FAKE_PAN', 'FAKE_4K', 'RELINK_TEST_FG_FAIL', 'RELINK_TEST_FRAMEGEN', 'RELINK_TEST_PRESS', 'JIT_OUT', 'FAKE_FRAMEGEN', 'RELINK_HOOK_SNAPSHOT', 'FAKE_RECREATE', 'RELINK_TEST_FG_DRIVERMAX', 'RELINK_TEST_TAB'
function Run-Case([string]$Name, [string]$Build, [string]$Mode, [int]$Frames, [string]$Ini, [hashtable]$Env, [string[]]$Expect, [string[]]$Never, [string]$IniKept = '') {
    if ($Only -and $Name -notmatch $Only) { return }
    $d = Join-Path $Dir $Build
    Set-Content -Encoding ascii (Join-Path $d 'relink_hook.ini') $Ini
    $log = Join-Path $d 'relink_hook.log'
    if (Test-Path $log) { Remove-Item $log }
    foreach ($k in $testEnv) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
    $env:FAKE_ADAPTER = 'NVIDIA'; $env:FAKE_PRESENT_SYNC = '1'; $env:RELINK_TEST_FRAMES = "$Frames"
    foreach ($k in $Env.Keys) { Set-Item "Env:$k" $Env[$k] }
    $so = Join-Path $d 'stdout.txt'
    $p = Start-Process -FilePath (Join-Path $d 'fake_game.exe') -ArgumentList $Mode -WorkingDirectory $d -NoNewWindow -PassThru -RedirectStandardOutput $so
    $null = $p.Handle
    $bad = @()
    if (-not $p.WaitForExit(120000)) { Stop-Process -Id $p.Id -Force; $bad += 'timeout' }
    elseif ($p.ExitCode -ne 0) { $bad += "exit code $($p.ExitCode)" }
    $text = $(if (Test-Path $log) { Get-Content $log -Raw } else { '' }) + (Get-Content $so -Raw)
    Copy-Item $log (Join-Path $Dir "log_$Name.txt") -ErrorAction SilentlyContinue
    if ($text -notmatch [regex]::Escape('[game exited normally]')) { $bad += 'game did not exit normally' }
    if ($text -match 'exception 0x') { $bad += 'exception in log' }
    if ($text -match 'hook cycle') { $bad += 'hook cycle' }
    if ($IniKept -and (Get-Content (Join-Path $d 'relink_hook.ini') -Raw) -notmatch $IniKept) { $bad += "ini not kept: /$IniKept/" }
    foreach ($e in $Expect) { if ($text -notmatch $e) { $bad += "missing /$e/" } }
    foreach ($e in $Never) { if ($text -match $e) { $bad += "unexpected /$e/" } }
    $rate = [regex]::Matches($text, '([\d.]+) fps drawn by the game, ([\d.]+) shown; \d+ frames: (\d+) with inputs, (\d+) with a picture without HUD, (\d+) got') | Select-Object -Last 1
    $note = if ($rate) { "  ($($rate.Groups[1].Value) drawn, $($rate.Groups[2].Value) shown per second; $($rate.Groups[5].Value) generated)" } else { '' }
    if ($bad.Count) { $script:fail++; Write-Host "FAIL  $Name$note"; $bad | ForEach-Object { Write-Host "        $_" } } else { Write-Host "PASS  $Name$note" }
}
# no menu_key in it: the mod then saves the whole file again, so every case also shows what a save keeps
function Ini([string]$Up, [string]$Fg, [string]$More = '') { return "[menu]`r`nframe_graph=1`r`n[upscaler]`r`nmode=$Up`r`ndlss_quality=performance`r`n[fsr]`r`nquality=performance`r`n$More`r`n[framegen]`r`nmode=$Fg`r`n" }
$game = @{ FAKE_GAMESC = '1'; FAKE_HUD = '1'; FAKE_PAN = '2' }
$sc = @('ResizeBuffers \d+x\d+ 0x00000000', 'waitable object ok', 'waitable object: 0 timeouts', 'overlay: ImGui')
$gen = 'fps drawn by the game, .* (299|300) got a generated frame'
$genRel = 'fps drawn by the game, .* (29\d|300) got a generated frame' # the release build logs the first 300 frames, start included
$normal = 'frame generation: (not started|off for this session), '
$xe = 'frame generation: XeSS-FG'
foreach ($u in 'dlss', 'fsr', 'xess') { Run-Case "generates_$u" dev jit 1000 (Ini $u 'xefg') $game ($sc + $gen + 'frame limit \d+ fps via CPU timer') @($normal) }
Run-Case 'limit_40' dev jit 700 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + $gen + 'frame limit 40 fps via CPU timer') @($normal)
Run-Case 'reflex_stays_off' dev jit 700 (Ini 'dlss' 'xefg' "[latency]`r`nreflex=on`r`nfps_limit=30") $game ($sc + $gen + 'frame pacing: .*, limit (?!30)\d+ \(CPU timer\)') @('Reflex: SetSleepMode') # the player's limit counts until the first picture is added
Run-Case 'menu' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_PRESS = '100,500'; RELINK_HOOK_SNAPSHOT = '300' }) ($sc + $gen + 'overlay: menu opened' + 'overlay: menu closed' + 'overlay: frame-time graph shown') @($normal)
Run-Case 'no_upscaler' dev jit 700 (Ini 'taa' 'xefg') $game ($sc + $xe + ' 0 with inputs') @($normal)
Run-Case 'game_like_lists' dev dlss 700 (Ini 'dlss' 'xefg') @{} @($xe, $gen) @($normal)
Run-Case 'resize_4k' dev win 400 (Ini 'dlss' 'xefg') @{} @($xe, 'ResizeBuffers 3840x2160 0x00000000', 'back buffer now 3840x2160') @($normal)
Run-Case 'recreated' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ FAKE_RECREATE = '1' }) ($sc + $gen + 'swapchain made again 0x00000000') @($normal)
foreach ($s in 'init', 'context', 'swapchain') { Run-Case "fail_$s" dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: not started, .*normal swapchain') @() }
foreach ($s in 'resize', 'present') { Run-Case "fail_$s" dev jit 300 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: off for this session, .*normal swapchain -> 0x00000000') @() }
Run-Case 'smooth_motion' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FRAMEGEN = '1' }) ($sc + 'not started, NVIDIA Smooth Motion is on') @($xe)
Run-Case 'other_layers' dev layer 300 (Ini 'dlss' 'xefg') @{} @('ResizeBuffers 3840x2160 0x00000000') @()
Run-Case 'off' dev jit 200 (Ini 'dlss' 'off') $game $sc @($xe, $normal)
Run-Case 'driver_limit' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_DRIVERMAX = '100' }) ($sc + $gen + 'at most 49 frames per second .*Max Frame Rate 100' + 'frame limit 49 fps via CPU timer') @($normal)
Run-Case 'driver_limit_none' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_DRIVERMAX = '0' }) ($sc + 'just under half the refresh rate, .*Max Frame Rate none') @($normal)
Run-Case 'no_upscaler_limit' dev jit 700 (Ini 'taa' 'xefg' "[latency]`r`nfps_limit=50") $game ($sc + $xe + 'limit 50 \(CPU timer\)') @($normal, 'frame limit 59 fps')
Run-Case 'skip_passes' dev dlss 700 ((Ini 'dlss' 'xefg') -replace 'dlss_quality', "skip_game_passes=1`r`ndlss_quality") @{} @($xe, $gen) @($normal)
Run-Case 'auto_resolution' dev jit 900 ((Ini 'dlss' 'xefg') -replace 'dlss_quality', "auto_resolution=1`r`nauto_target_fps=120`r`ndlss_quality") $game ($sc + $gen) @($normal)
Run-Case 'menu_tab' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_PRESS = '100,500'; RELINK_TEST_TAB = '1' }) ($sc + $gen + 'overlay: menu closed') @($normal) '(?s)\[framegen\].*mode=xefg'
Run-Case 'fail_version' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = 'version' }) ($sc + 'not started, XeSS-FG [\d.]+ with XeLL [\d.]+ is not a version') @($xe)
Run-Case 'fail_inputs' dev jit 300 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = 'inputs' }) ($sc + 'off for this session, no shared textures for the frame.s inputs; normal swapchain -> 0x00000000') @()
# the release build
$kept = '(?s)\[framegen\].*\nmode=xefg.*\nfps_limit=40'
foreach ($u in 'dlss', 'fsr', 'xess') { Run-Case "rel_generates_$u" rel jit 700 ((Ini $u 'xefg') + "fps_limit=40`r`n") $game ($sc + $xe + $genRel + 'frame limit 40 fps via CPU timer') @($normal, 'differs from the one without HUD') $kept }
Run-Case 'rel_automatic' rel jit 700 (Ini 'dlss' 'xefg') $game ($sc + $xe + $genRel + 'just under half') @($normal) '(?s)\[framegen\].*\nmode=xefg.*\nfps_limit=0'
Run-Case 'rel_no_upscaler' rel jit 400 (Ini 'taa' 'xefg') $game ($sc + $xe + ' 0 with inputs') @($normal)
Run-Case 'rel_resize_4k' rel win 400 (Ini 'dlss' 'xefg') @{} @($xe, 'back buffer now 3840x2160') @($normal)
Run-Case 'rel_recreated' rel jit 700 (Ini 'dlss' 'xefg') ($game + @{ FAKE_RECREATE = '1' }) ($sc + $genRel + 'swapchain made again 0x00000000') @($normal)
Run-Case 'rel_off' rel jit 200 (Ini 'dlss' 'off') $game $sc @('frame generation', 'XeSS-FG') '(?s)\[framegen\].*\nmode=off.*\nfps_limit=0'
Run-Case 'rel_old_ini' rel jit 200 ((Ini 'dlss' 'off') -replace '(?s)\[framegen\].*', '') $game $sc @('frame generation', 'XeSS-FG') '(?s)dlss_quality=performance.*\[framegen\].*\nmode=off.*\nfps_limit=0'
$gone = 'frame generation: not started, {0} is not next to the mod; the game gets its normal swapchain'
Run-Case 'rel_files_missing' none jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxess_fg.dll')) @($xe) $kept
Run-Case 'rel_xell_missing' onlyfg jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxell.dll')) @($xe) $kept
Run-Case 'rel_xefg_missing' onlyll jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxess_fg.dll')) @($xe) $kept
Run-Case 'rel_not_intel' bad jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + 'not started, libxell.dll (has no valid signature|is signed by)') @($xe) $kept
Write-Host ''
if ($fail) { Write-Host "FRAME GENERATION TESTS: $fail FAILED" } else { Write-Host 'FRAME GENERATION TESTS: ALL PASSED' }
exit $fail
