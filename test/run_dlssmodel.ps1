# Cases for run_dlssmodel.cmd: the preset DLSS is created with, per card name and menu choice (fake game, jit mode).
# The status line comes from the problem report. It shows the driver's preset instead when the NVIDIA app forces one, so
# it is only compared when the log reports no such override.
param([string]$Dir)
$ErrorActionPreference = 'Stop'
$fail = 0
$k = 11, 'Transformer, preset K'; $auto = 0, 'automatic model'; $m = 13, 'Transformer 2, preset M'; $e = 5, 'CNN, preset E'
$old2 = 'NVIDIA GeForce RTX 2070 with Max-Q Design'; $old3 = 'NVIDIA GeForce RTX 3060 Laptop GPU'
$cases = @(
    @{ n = 'rtx20_performance'; gpu = $old2; ini = 'dlss_quality=performance'; want = $k }
    @{ n = 'rtx30_performance'; gpu = $old3; ini = 'dlss_quality=performance'; want = $k; menu = 1 } # testrun_dlssmodel\menu_*.dds shows the menu
    @{ n = 'rtx30_default_key'; gpu = $old3; ini = "dlss_quality=performance`r`ndlss_preset=default"; want = $k }
    @{ n = 'rtx30_ultra_performance'; gpu = $old3; ini = 'dlss_quality=ultra_performance'; want = $k }
    @{ n = 'rtx30_balanced'; gpu = $old3; ini = 'dlss_quality=balanced'; want = $k }
    @{ n = 'rtx30_quality'; gpu = $old3; ini = 'dlss_quality=quality'; want = $k }
    @{ n = 'rtx30_dlaa'; gpu = $old3; ini = 'dlss_quality=dlaa'; want = $k }
    @{ n = 'rtx40_performance'; gpu = 'NVIDIA GeForce RTX 4060 Laptop GPU'; ini = 'dlss_quality=performance'; want = $auto; menu = 1 }
    @{ n = 'rtx50_performance'; gpu = 'NVIDIA GeForce RTX 5070 Ti'; ini = 'dlss_quality=performance'; want = $auto }
    @{ n = 'ada_pro'; gpu = 'NVIDIA RTX 3000 Ada Generation Laptop GPU'; ini = 'dlss_quality=performance'; want = $auto }
    @{ n = 'unknown'; gpu = 'NVIDIA Graphics Device'; ini = 'dlss_quality=performance'; want = $auto }
    # a choice in the menu always wins
    @{ n = 'rtx30_manual_m'; gpu = $old3; ini = "dlss_quality=performance`r`ndlss_preset=M"; want = $m; menu = 1 }
    @{ n = 'rtx20_manual_e'; gpu = $old2; ini = "dlss_quality=performance`r`ndlss_preset=E"; want = $e }
    # automatic resolution: K on every card, as before
    @{ n = 'rtx40_auto_resolution'; gpu = 'NVIDIA GeForce RTX 4070'; ini = "dlss_quality=performance`r`nauto_resolution=1"; want = $k; menu = 1 }
)
foreach ($c in $cases) {
    foreach ($f in 'relink_hook.log', 'relink_hook_report.txt', 'overlay_snapshot.dds') { Remove-Item (Join-Path $Dir $f) -ErrorAction SilentlyContinue }
    [IO.File]::WriteAllText((Join-Path $Dir 'relink_hook.ini'), "[upscaler]`r`nmode=dlss`r`n$($c.ini)`r`n")
    $env:FAKE_ADAPTER = 'NVIDIA'; $env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = '110'; $env:RELINK_TEST_REPORT = '85'
    $env:RELINK_TEST_ADAPTER = $c.gpu; $env:RELINK_HOOK_MENU = '1'; $env:RELINK_HOOK_SNAPSHOT = '90'; $env:RELINK_TEST_ADVANCED = '1'
    $p = Start-Process (Join-Path $Dir 'fake_game.exe') 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir 'stdout.txt')
    $null = $p.Handle; $bad = @()
    if (-not $p.WaitForExit(120000)) { Stop-Process -Id $p.Id -Force; $bad += 'timeout' } elseif ($p.ExitCode -ne 0) { $bad += "exit code $($p.ExitCode)" }
    $log = [IO.File]::ReadAllText((Join-Path $Dir 'relink_hook.log')); [IO.File]::WriteAllText((Join-Path $Dir "log_$($c.n).txt"), $log)
    $rp = Join-Path $Dir 'relink_hook_report.txt'; $report = if (Test-Path $rp) { [IO.File]::ReadAllText($rp) } else { '' }
    if (-not $log.Contains('[game exited normally]')) { $bad += 'did not exit normally' }
    if ($log -match 'exception 0x') { $bad += 'exception in log' }
    if (-not $log.Contains("adapter name for a test: $($c.gpu)")) { $bad += 'card name not faked' }
    $made = [regex]::Matches($log, 'DLSS: feature created [^\r\n]*, quality \d+, preset (\d+) \(([^)]*)\)')
    if (-not $made.Count) { $bad += 'no DLSS feature created' }
    foreach ($x in $made) { if ([int]$x.Groups[1].Value -ne $c.want[0] -or $x.Groups[2].Value -ne $c.want[1]) { $bad += "created with preset $($x.Groups[1].Value) ($($x.Groups[2].Value))" } }
    $st = [regex]::Match($report, 'DLSS active: [^\r\n]*').Value
    if (-not $st) { $bad += 'no status line in the report' }
    elseif ($log -match 'the NVIDIA driver uses its own model preset') { $st += '   [NVIDIA app override: not compared]' }
    elseif (-not $st.Contains($c.want[1])) { $bad += "status line: $st" }
    if ($c.menu) { Copy-Item (Join-Path $Dir 'overlay_snapshot.dds') (Join-Path $Dir "menu_$($c.n).dds") -ErrorAction SilentlyContinue }
    if ($bad) { $fail++; Write-Output "$($c.n): FAIL - $($bad -join '; ')" } else { Write-Output "$($c.n): PASS   $st" }
}
if ($fail) { Write-Output "DLSS MODEL TESTS: $fail FAILED"; exit 1 }
Write-Output 'DLSS MODEL TESTS: ALL PASSED'
exit 0
