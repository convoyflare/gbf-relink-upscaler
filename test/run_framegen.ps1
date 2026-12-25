# Cases for run_framegen.cmd (see there). Every case must exit normally, without an exception, whatever fails inside.
param([string]$Dir, [string]$Only = '')
$ErrorActionPreference = 'Stop'
$fail = 0
$env:TEST_HIDDEN = '0' # frame generation needs a window that is really shown
$testEnv = 'FAKE_GAMESC', 'FAKE_HUD', 'FAKE_PAN', 'FAKE_4K', 'RELINK_TEST_FG_FAIL', 'RELINK_TEST_FRAMEGEN', 'RELINK_TEST_PRESS', 'JIT_OUT', 'FAKE_FRAMEGEN', 'RELINK_HOOK_SNAPSHOT', 'FAKE_RECREATE', 'FAKE_RESIZE', 'RELINK_TEST_FG_DRIVERMAX', 'RELINK_TEST_TAB', 'RELINK_TEST_FGSEQ', 'RELINK_TEST_FG_NOFILES'
# The game goes on with its own pictures while a generator starts, and NVIDIA's takes up to 3 seconds. So every number of a
# frame that comes after the first start (chosen in the ini, or the first one in RELINK_TEST_FGSEQ) is moved by this many.
$wait = 500
function Later([string]$Numbers, [int]$From) { ($Numbers -split ',' | ForEach-Object { $at, $what = $_ -split ':', 2; $n = [int]$at; if ($n -gt $From) { $n += $wait }; if ($what) { "${n}:$what" } else { "$n" } }) -join ',' }
function Run-Case([string]$Name, [string]$Build, [string]$Mode, [int]$Frames, [string]$Ini, [hashtable]$Env, [string[]]$Expect, [string[]]$Never, [string]$IniKept = '') {
    if ($Only -and $Name -notmatch $Only) { return }
    $first = if ($Ini -match '\[framegen\]\s+mode=(?!off)') { 0 } elseif ($Env.RELINK_TEST_FGSEQ -match '(\d+):[xdf]') { [int]$Matches[1] } else { -1 }
    if ($first -ge 0) {
        $Env = $Env.Clone(); $Frames += $wait
        foreach ($k in 'RELINK_TEST_FGSEQ', 'RELINK_TEST_PRESS', 'RELINK_HOOK_SNAPSHOT') { if ($Env[$k]) { $Env[$k] = Later $Env[$k] $first } }
    }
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
$normal = 'frame generation: (not switched on|stopped), '
$nothing = 'frame generation|XeSS-FG|DLSS-FG|FSR-FG'       # nobody chose one, now or before: not one line
$ready = 'frame generation: off, can be switched on in the menu; the game has its own swapchain'   # one was used before
$chosen = 'frame generation: chosen; the game shows its own pictures until it is ready'
$xe = 'frame generation: XeSS-FG \d'
foreach ($u in 'dlss', 'fsr', 'xess') { Run-Case "generates_$u" dev jit 1000 (Ini $u 'xefg') $game ($sc + $gen + 'frame limit \d+ fps via CPU timer') @($normal) }
Run-Case 'limit_40' dev jit 700 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + $gen + 'frame limit 40 fps via CPU timer') @($normal)
foreach ($m in 'xefg', 'dlssg') { Run-Case "limit_too_high_$m" dev jit 700 ((Ini 'dlss' $m) + "fps_limit=300`r`n") ($game + @{ RELINK_TEST_FG_DRIVERMAX = '100' }) ($sc + $gen + "at most 49 frames per second drawn by the game \(just under half the driver's Max Frame Rate; \[framegen\] fps_limit is above that and not used" + 'frame limit 49 fps via CPU timer') @($normal) "(?s)\[framegen\].*\nmode=$m.*\nfps_limit=300" } # what the screen or driver cannot show only adds delay
Run-Case 'reflex_stays_off' dev jit 700 (Ini 'dlss' 'xefg' "[latency]`r`nreflex=on`r`nfps_limit=30") $game ($sc + $gen + 'frame pacing: .*, limit (?!30)\d+ \(CPU timer\)') @('(?s)switched on in \d.*Reflex: SetSleepMode\(low-latency 1') # Reflex and the player's limit count until it is there
Run-Case 'menu' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_PRESS = '100,500'; RELINK_HOOK_SNAPSHOT = '300' }) ($sc + $gen + 'overlay: menu opened' + 'overlay: menu closed' + 'overlay: frame-time graph shown') @($normal)
Run-Case 'no_upscaler' dev jit 700 (Ini 'taa' 'xefg') $game ($sc + $xe + $gen) @($normal) # the game's own TAA picture
Run-Case 'aa_off' dev jit 700 (Ini 'off' 'xefg') $game ($sc + $xe + $gen) @($normal)
Run-Case 'game_like_lists' dev dlss 700 (Ini 'dlss' 'xefg') @{} @($xe, $gen) @($normal)
$late = @{ FAKE_RESIZE = '505' }                            # while a generator runs; in all other cases before frame 5, as the game does it
Run-Case 'resize_4k' dev win 400 (Ini 'dlss' 'xefg') $late @($xe, 'ResizeBuffers 3840x2160 0x00000000', 'back buffer now 3840x2160') @($normal)
Run-Case 'recreated' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ FAKE_RECREATE = '1' }) ($sc + $gen + 'swapchain made again 0x00000000') @($normal)
foreach ($s in 'init', 'context', 'swapchain') { Run-Case "fail_$s" dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: not switched on, .*normal swapchain') @() }
foreach ($s in 'resize', 'present') { Run-Case "fail_$s" dev jit 300 (Ini 'dlss' 'xefg') ($game + $late + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: stopped, .*normal swapchain -> 0x00000000') @() }
Run-Case 'smooth_motion' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FRAMEGEN = '1' }) ($sc + 'not switched on, NVIDIA Smooth Motion is on') @($xe)
Run-Case 'other_smooth_motion' dev jit 200 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FRAMEGEN = '1'; RELINK_TEST_FGSEQ = '100:xefg' }) ($sc + 'not switched on, NVIDIA Smooth Motion is on') @($xe)
Run-Case 'other_layers' dev layer 300 (Ini 'dlss' 'xefg') @{} @('ResizeBuffers 3840x2160 0x00000000') @()
Run-Case 'off' dev jit 200 (Ini 'dlss' 'off') $game $sc @($nothing)
Run-Case 'off_no_files' dev jit 200 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FG_NOFILES = '1' }) $sc @($nothing)
Run-Case 'off_smooth_motion' dev jit 200 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FRAMEGEN = '1' }) $sc @($nothing)
Run-Case 'off_other_layers' dev layer 300 (Ini 'dlss' 'off') @{} @('ResizeBuffers 3840x2160 0x00000000') @($nothing)
Run-Case 'driver_limit' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_DRIVERMAX = '100' }) ($sc + $gen + 'at most 49 frames per second .*Max Frame Rate 100' + 'frame limit 49 fps via CPU timer') @($normal)
Run-Case 'driver_limit_none' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_DRIVERMAX = '0' }) ($sc + 'just under half the refresh rate, .*Max Frame Rate none') @($normal)
foreach ($m in 'xefg', 'dlssg', 'fsrfg') { Run-Case "no_inputs_limit_$m" dev win 400 (Ini 'dlss' $m "[latency]`r`nfps_limit=50") @{} @('frame pacing: .*, limit 50 \(CPU timer\)') @($normal, 'frame limit 59 fps', $gen) } # nothing is added there: the player's own limit counts
Run-Case 'skip_passes' dev dlss 700 ((Ini 'dlss' 'xefg') -replace 'dlss_quality', "skip_game_passes=1`r`ndlss_quality") @{} @($xe, $gen) @($normal)
Run-Case 'auto_resolution' dev jit 900 ((Ini 'dlss' 'xefg') -replace 'dlss_quality', "auto_resolution=1`r`nauto_target_fps=120`r`ndlss_quality") $game ($sc + $gen) @($normal)
Run-Case 'menu_tab' dev jit 700 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_PRESS = '100,500'; RELINK_TEST_TAB = '1' }) ($sc + $gen + 'overlay: menu closed') @($normal) '(?s)\[framegen\].*mode=xefg'
Run-Case 'fail_version' dev jit 200 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = 'version' }) ($sc + 'not switched on, XeSS-FG [\d.]+ with XeLL [\d.]+ is not a version') @($xe)
Run-Case 'fail_inputs' dev jit 300 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = 'inputs' }) ($sc + 'stopped, no shared textures for the frame.s inputs; normal swapchain -> 0x00000000') @()
# the release build
$kept = '(?s)\[framegen\].*\nmode=xefg.*\nfps_limit=40'
foreach ($u in 'dlss', 'fsr', 'xess') { Run-Case "rel_generates_$u" rel jit 700 ((Ini $u 'xefg') + "fps_limit=40`r`n") $game ($sc + $xe + $genRel + 'frame limit 40 fps via CPU timer') @($normal, 'differs from the one without HUD') $kept }
Run-Case 'last_only_if_it_works' dev jit 300 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FG_FAIL = 'init'; RELINK_TEST_FGSEQ = '100:xefg,250:off' }) ($sc + 'not switched on, .*normal swapchain') @() '(?s)\[framegen\].*\nmode=off.*\nlast=off' # it would get ready at every start
Run-Case 'rel_automatic' rel jit 700 (Ini 'dlss' 'xefg') $game ($sc + $xe + $genRel + 'just under half') @($normal) '(?s)\[framegen\].*\nmode=xefg.*\nfps_limit=0'
Run-Case 'rel_no_upscaler' rel jit 400 (Ini 'taa' 'xefg') $game ($sc + $xe + $genRel) @($normal)
Run-Case 'rel_resize_4k' rel win 400 (Ini 'dlss' 'xefg') $late @($xe, 'back buffer now 3840x2160') @($normal)
Run-Case 'rel_recreated' rel jit 700 (Ini 'dlss' 'xefg') ($game + @{ FAKE_RECREATE = '1' }) ($sc + $genRel + 'swapchain made again 0x00000000') @($normal)
Run-Case 'rel_off' rel jit 200 (Ini 'dlss' 'off') $game $sc @($nothing) '(?s)\[framegen\].*\nmode=off.*\nfps_limit=0'
Run-Case 'rel_off_no_files' none jit 200 (Ini 'dlss' 'off') $game $sc @($nothing) '(?s)\[framegen\].*\nmode=off.*\nfps_limit=0'
Run-Case 'rel_old_ini' rel jit 200 ((Ini 'dlss' 'off') -replace '(?s)\[framegen\].*', '') $game $sc @($nothing) '(?s)dlss_quality=performance.*\[framegen\].*\nmode=off.*\nfps_limit=0.*\nlast=off'
$gone = 'frame generation: not switched on, {0} is not next to the mod; normal swapchain'
Run-Case 'rel_files_missing' none jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxess_fg.dll')) @($xe) $kept
Run-Case 'rel_xell_missing' onlyfg jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxell.dll')) @($xe) $kept
Run-Case 'rel_xefg_missing' onlyll jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + ($gone -f 'libxess_fg.dll')) @($xe) $kept
Run-Case 'rel_not_intel' bad jit 200 ((Ini 'dlss' 'xefg') + "fps_limit=40`r`n") $game ($sc + 'not switched on, libxell.dll (has no valid signature|is signed by)') @($xe) $kept
# NVIDIA DLSS and AMD FSR frame generation
$ng = 'frame generation: DLSS-FG on the game'; $am = 'frame generation: FSR-FG on the game'
foreach ($k in @(@('nv', 'dlssg', $ng, 'XeSS-FG|FSR-FG', 'nvngx_dlssg.dll'), @('amd', 'fsrfg', $am, 'XeSS-FG|DLSS-FG', 'amd_fidelityfx_framegeneration_dx12.dll'))) {
    $n, $m, $its, $others, $file = $k
    foreach ($u in 'dlss', 'fsr', 'xess', 'taa') { Run-Case "${n}_generates_$u" dev jit 1000 (Ini $u $m) $game ($sc + $its + $gen) @($normal, $others) "(?s)\[framegen\].*\nmode=$m" }
    Run-Case "${n}_aa_off" dev jit 700 (Ini 'off' $m) $game ($sc + $its + $gen) @($normal)
    Run-Case "${n}_reflex_stays_off" dev jit 700 (Ini 'dlss' $m "[latency]`r`nreflex=on`r`nfps_limit=30") $game ($sc + $gen + 'frame pacing: .*, limit (?!30)\d+ \(CPU timer\)') @($normal, '(?s)switched on in \d.*Reflex: SetSleepMode\(low-latency 1')
    Run-Case "${n}_menu_tab" dev jit 700 (Ini 'dlss' $m) ($game + @{ RELINK_TEST_PRESS = '100,500'; RELINK_TEST_TAB = '1'; RELINK_HOOK_SNAPSHOT = '300' }) ($sc + $gen + 'overlay: menu closed') @($normal) "(?s)\[framegen\].*mode=$m"
    Run-Case "${n}_resize_4k" dev win 900 (Ini 'dlss' $m) @{ FAKE_RESIZE = '1005' } @($its, 'back buffer now 3840x2160') @($normal)
    Run-Case "${n}_recreated" dev jit 700 (Ini 'dlss' $m) ($game + @{ FAKE_RECREATE = '1' }) ($sc + $gen + 'swapchain made again 0x00000000') @($normal)
    Run-Case "${n}_auto_resolution" dev jit 900 ((Ini 'dlss' $m) -replace 'dlss_quality', "auto_resolution=1`r`nauto_target_fps=120`r`ndlss_quality") $game ($sc + $gen) @($normal)
    Run-Case "${n}_skip_passes" dev dlss 700 ((Ini 'dlss' $m) -replace 'dlss_quality', "skip_game_passes=1`r`ndlss_quality") @{} @($its, $gen) @($normal)
    foreach ($s in 'init', 'context', 'swapchain') { Run-Case "${n}_fail_$s" dev jit 200 (Ini 'dlss' $m) ($game + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: not switched on, .*normal swapchain') @() }
    foreach ($s in 'resize', 'present', 'inputs') { Run-Case "${n}_fail_$s" dev jit 300 (Ini 'dlss' $m) ($game + $late + @{ RELINK_TEST_FG_FAIL = $s }) ($sc + 'frame generation: stopped, .*normal swapchain -> 0x00000000') @() }
    Run-Case "${n}_smooth_motion" dev jit 200 (Ini 'dlss' $m) ($game + @{ RELINK_TEST_FRAMEGEN = '1' }) ($sc + 'not switched on, NVIDIA Smooth Motion is on') @($its)
    Run-Case "${n}_rel_generates" rel jit 700 (Ini 'dlss' $m) $game ($sc + $its + $genRel) @($normal) "(?s)\[framegen\].*\nmode=$m"
    Run-Case "${n}_rel_taa" rel jit 700 (Ini 'taa' $m) $game ($sc + $its + $genRel) @($normal)
    Run-Case "${n}_rel_file_missing" none jit 200 (Ini 'dlss' $m) $game ($sc + ($gone -f $file)) @($its) "(?s)\[framegen\].*\nmode=$m"
}
# switched in the menu while the game runs, also when it was started with it off
$on = 'switched on in \d+ ms'; $off = 'switched off in \d+ ms'; $got = 'fps drawn by the game, .* (29\d|300) got a generated frame'
$saved = '(?s)\[framegen\].*\nmode={0}'
$made = '-FG is ready to be switched on \(\d+ ms, while the game loads\)'
Run-Case 'rel_ready' rel jit 700 ((Ini 'dlss' 'off') + "last=dlssg`r`n") $game ($sc + $ready + $made) @('XeSS-FG', $normal) '(?s)\[framegen\].*\nmode=off.*\nlast=dlssg'
Run-Case 'rel_ready_fails' bad jit 700 ((Ini 'dlss' 'off') + "last=xefg`r`n") $game ($sc + $ready + 'XeSS-FG did not get ready: libxell.dll (has no valid signature|is signed by)') @($made)
foreach ($k in @(@('xefg', $xe, 'DLSS-FG|FSR-FG'), @('dlssg', $ng, 'XeSS-FG|FSR-FG'), @('fsrfg', $am, 'XeSS-FG|DLSS-FG'))) {
    $m, $its, $others = $k
    Run-Case "switch_$m" dev jit 1300 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FGSEQ = "150:$m,600:off,700:$m,1150:off" }) ($sc + "(?s)$chosen.*$its.*$on.*$got.*$off.*$its.*$on.*$got.*$off") @($normal, $others, $made) "(?s)\[framegen\].*\nmode=off.*\nlast=$m"
    # used before: it gets ready while the game loads, before or after its first picture (a new folder: its shaders are compiled once, up to 3 s)
    foreach ($u in 'dlss', 'fsr', 'taa') { Run-Case "ready_${m}_$u" dev jit 1300 ((Ini $u 'off') + "last=$m`r`n") ($game + @{ RELINK_TEST_FGSEQ = "700:$m,750:off" }) ($sc + $ready + $made + "(?s)$its.*switched on in \d{1,4} ms.*$got.*$off") @($normal, $others) "(?s)\[framegen\].*\nmode=off.*\nlast=$m" }
    Run-Case "ready_${m}_at_once" dev jit 700 ((Ini 'dlss' 'off') + "last=$m`r`n") ($game + @{ RELINK_TEST_FGSEQ = "2:$m" }) ($sc + $ready + $made + "(?s)$its.*$on.*$got") @($normal, $others)
    Run-Case "ready_${m}_unused" dev jit 700 ((Ini 'dlss' 'off') + "last=$m`r`n") $game ($sc + $ready + $made) @($normal, $its, $others) "(?s)\[framegen\].*\nmode=off.*\nlast=$m"
    Run-Case "ready_${m}_no_files" dev jit 200 ((Ini 'dlss' 'off') + "last=$m`r`n") ($game + @{ RELINK_TEST_FG_NOFILES = '1' }) $sc @($nothing) "(?s)\[framegen\].*\nmode=off.*\nlast=$m"
    Run-Case "ready_${m}_exit" dev jit 3 ((Ini 'dlss' 'off') + "last=$m`r`n") $game @($ready) @($its)
    foreach ($u in 'fsr', 'xess', 'taa', 'off') { Run-Case "switch_${m}_$u" dev jit 700 (Ini $u 'off') ($game + @{ RELINK_TEST_FGSEQ = "150:$m" }) ($sc + "(?s)$chosen.*$its.*$on.*$got") @($normal, $others) ($saved -f $m) }
    Run-Case "switch_${m}_from_on" dev jit 900 (Ini 'dlss' $m) ($game + @{ RELINK_TEST_FGSEQ = '330:off,430:' + $m }) ($sc + "(?s)$its.*$got.*$off.*$its.*$on.*$got") @($normal, $ready, $others)
    Run-Case "switch_${m}_resize_4k" dev win 400 (Ini 'dlss' 'off') @{ FAKE_RESIZE = '505'; RELINK_TEST_FGSEQ = "20:$m,300:off" } @('ResizeBuffers 3840x2160 0x00000000', "(?s)$its.*$on.*back buffer now 3840x2160.*$off") @($normal)
    Run-Case "switch_${m}_recreated" dev jit 700 (Ini 'dlss' 'off') ($game + @{ FAKE_RECREATE = '1'; RELINK_TEST_FGSEQ = "150:$m" }) ($sc + 'swapchain made again 0x00000000' + "(?s)$chosen.*$its.*$on.*$got") @($normal)
    Run-Case "switch_${m}_menu" dev jit 700 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_PRESS = '100,600'; RELINK_TEST_TAB = '1'; RELINK_HOOK_SNAPSHOT = '400'; RELINK_TEST_FGSEQ = "150:$m" }) ($sc + 'overlay: menu opened' + 'overlay: menu closed' + "(?s)$chosen.*$its.*$on.*$got") @($normal) ($saved -f $m)
    Run-Case "switch_${m}_lists" dev dlss 700 (Ini 'dlss' 'off') @{ RELINK_TEST_FGSEQ = "150:$m" } @("(?s)$chosen.*$its.*$on.*$got") @($normal)
    Run-Case "switch_${m}_limit" dev jit 1300 (Ini 'dlss' $m) ($game + @{ RELINK_TEST_FGSEQ = '330:40,1000:0' }) ($sc + $got + '(?s)just under half.*at most 40 frames per second drawn by the game \(\[framegen\] fps_limit((?!just under half).)*generation: (3[6-9]|4[0-3])\.\d fps drawn by the game.*just under half') @($normal, $off, "(?s)$on.*$on") '(?s)\[framegen\].*\nfps_limit=0'
    Run-Case "switch_${m}_reflex" dev jit 900 (Ini 'dlss' 'off' "[latency]`r`nreflex=on`r`nfps_limit=30") ($game + @{ RELINK_TEST_FGSEQ = "150:$m,600:off" }) ($sc + "(?s)Reflex: SetSleepMode.*$its.*$on.*limit (?!30)\d+ \(CPU timer\).*$off") @($normal)
    # a refused start: the game keeps its normal picture, and off and on again tries once more
    foreach ($s in 'init', 'context', 'swapchain') { Run-Case "switch_${m}_fail_$s" dev jit 400 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FG_FAIL = $s; RELINK_TEST_FGSEQ = "100:$m,200:off,250:$m" }) ($sc + "(?s)$chosen.*not switched on, .*normal swapchain.*not switched on, .*normal swapchain") @($on) ($saved -f $m) }
    Run-Case "switch_${m}_fail_inputs" dev jit 500 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FG_FAIL = 'inputs'; RELINK_TEST_FGSEQ = "100:$m,250:off,300:$m" }) ($sc + "(?s)$chosen.*$on.*stopped, no shared textures for the frame.s inputs; normal swapchain -> 0x00000000.*$off.*$on.*stopped, no shared textures") @()
}
# all six direct changes, each with the time for a first start
foreach ($k in @(@('', @('xefg', $xe), @('dlssg', $ng), @('fsrfg', $am)), @('_back', @('fsrfg', $am), @('dlssg', $ng), @('xefg', $xe)))) {
    $n, $a, $b, $c = $k
    Run-Case "switch_between$n" dev jit 2550 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FGSEQ = "100:$($a[0]),450:$($b[0]),1300:$($c[0]),2150:$($a[0])" }) ($sc + "(?s)$chosen.*$($a[1]).*$on.*$got.*$($b[1]).*$on.*$got.*$($c[1]).*$on.*$got.*$($a[1]).*$on.*$got") @($normal) ($saved -f $a[0])
}
Run-Case 'switch_often' dev jit 900 (Ini 'dlss' 'off') ($game + @{ RELINK_TEST_FGSEQ = (((0..19) | ForEach-Object { "$(60 + 20 * $_):" + ('dlssg', 'off', 'xefg', 'off', 'fsrfg', 'off')[$_ % 6] }) -join ',') + ',460:dlssg' }) ($sc + $on + $off + "(?s)DLSS-FG on the game.*$got") @($normal)
Run-Case 'switch_start_failed' dev jit 1600 (Ini 'dlss' 'xefg') ($game + @{ RELINK_TEST_FG_FAIL = 'version'; RELINK_TEST_FGSEQ = '150:dlssg' }) ($sc + "(?s)not switched on, XeSS-FG [\d.]+ with XeLL [\d.]+ is not a version.*$ng.*$on.*$got") @() ($saved -f 'dlssg')
Write-Host ''
if ($fail) { Write-Host "FRAME GENERATION TESTS: $fail FAILED" } else { Write-Host 'FRAME GENERATION TESTS: ALL PASSED' }
exit $fail
