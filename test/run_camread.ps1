# Cases for run_camread.cmd: on each GPU once for the time (the status line of the developer build) and once with every
# skipped window read again and compared.
param([string]$Dir)
$ErrorActionPreference = 'Stop'
$fail = 0; $ran = 0
$names = (Get-CimInstance Win32_VideoController).Name
$env:FAKE_PRESENT_SYNC = '0'; $env:RELINK_TEST_FRAMES = '1600'; $env:FAKE_VIEWBINDS = '420' # long enough for two status reports (5 s each)
Set-Content -Encoding ascii (Join-Path $Dir 'relink_hook.ini') "[upscaler]`r`nmode=fsr`r`n[fsr]`r`nquality=performance`r`nbackend=builtin`r`n[latency]`r`nfps_limit=0`r`n"
foreach ($gpu in 'NVIDIA', 'Radeon') {
    if (-not ($names -match $gpu)) { Write-Host "no $gpu GPU: skipped"; continue }
    foreach ($check in '0', '1') {
        $ran++
        $env:FAKE_ADAPTER = $gpu; $env:RELINK_TEST_VIEWCHECK = $check
        $log = Join-Path $Dir 'relink_hook.log'
        if (Test-Path $log) { Remove-Item $log }
        $p = Start-Process -FilePath (Join-Path $Dir 'fake_game.exe') -ArgumentList 'jit' -WorkingDirectory $Dir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $Dir 'out.txt')
        $ok = $true
        if (-not $p.WaitForExit(120000)) { Stop-Process -Id $p.Id -Force; Write-Host '  FAIL: timeout'; $ok = $false }
        $text = if (Test-Path $log) { Get-Content $log -Raw } else { '' }
        Write-Host "################ $gpu $(if ($check -eq '1') { 'check' } else { 'time' })"
        if ($text -notmatch [regex]::Escape('[game exited normally]') -or $text -match 'exception 0x') { Write-Host '  FAIL: exception or no normal exit'; $ok = $false }
        $j = [regex]::Matches($text, 'jitter: from view cb (\d+), from Halton index (\d+)')
        if (-not $j.Count -or [int]$j[$j.Count - 1].Groups[1].Value -lt 100 -or $j[$j.Count - 1].Groups[2].Value -ne '0') { Write-Host '  FAIL: jitter not read from the camera window in every frame'; $ok = $false }
        if ($text -match 'jitter: view cb \(0\.528, -0\.459\)') { Write-Host "  FAIL: a frame was given the other camera's jitter"; $ok = $false }
        $want = if ($check -eq '1') { 'view check: \d+ skipped.*' } else { 'view cb read time: .*' }
        $m = [regex]::Matches($text, $want)
        if ($m.Count) { Write-Host "  $($m[$m.Count - 1].Value.Trim())" } else { Write-Host "  FAIL: no line '$want'"; $ok = $false }
        if ($check -eq '1' -and $m.Count -and $m[$m.Count - 1].Value -notmatch 'view check: [1-9]\d* skipped windows read again, 0 differed') { Write-Host '  FAIL: a skipped window had changed'; $ok = $false }
        if ($ok) { Write-Host '  PASS' } else { $fail++ }
    }
}
Remove-Item Env:FAKE_ADAPTER, Env:FAKE_PRESENT_SYNC, Env:RELINK_TEST_FRAMES, Env:FAKE_VIEWBINDS, Env:RELINK_TEST_VIEWCHECK -ErrorAction SilentlyContinue
if ($fail -or -not $ran) { Write-Output "CAMERA READ TESTS: $fail FAILED, $ran ran"; exit 1 }
Write-Output 'CAMERA READ TESTS: ALL PASSED'
exit 0
