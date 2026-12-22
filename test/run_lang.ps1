# Cases for run_lang.cmd: the menu in other languages on the fake game (developer build). Every case has its own folder,
# four run at a time. overlay_snapshot.dds in a case's folder shows the menu.
param([string]$Dir, [string]$Bin)
$ErrorActionPreference = 'Stop'
$fail = 0
$utf8 = New-Object System.Text.UTF8Encoding $false
$po = "msgid `"`"`nmsgstr `"`"`n`"Language: {0}\n`"`n`"X-Native-Name: {1}\n`"`n`"X-English-Name: {1}\n`"`n`"X-Font: latin\n`"`n`nmsgid `"Quality level`"`nmsgstr `"EXTERNAL`"`n"
$menu = @{ RELINK_HOOK_MENU = '1'; RELINK_HOOK_SNAPSHOT = '90'; RELINK_TEST_FRAMES = '110' }
function M($h) { $r = @{} + $menu; foreach ($k in $h.Keys) { $r[$k] = $h[$k] }; $r }
$ok = 'menu language: {0} \(\d+ texts, \d+ machine translated, 0 of \d+ characters missing in the font\)'
$cases = @(
    # English: nothing about languages happens, the ini gains language=en
    @{ n = 'en'; ini = ''; env = $menu; want = @(); not = @('menu language', 'menu status: failure'); keep = 'language=en' }
    @{ n = 'de'; ini = 'language=de'; env = $menu; want = @($ok -f 'de'); not = @('menu language: font'); keep = 'language=de' }
    @{ n = 'ja'; ini = 'language=ja'; env = $menu; want = @(($ok -f 'ja'), 'menu language: font (Yu|meiryo)'); not = @(); keep = 'language=ja' }
    @{ n = 'zh-CN'; ini = 'language=zh-CN'; env = $menu; want = @(($ok -f 'zh-CN'), 'menu language: font msyh'); not = @(); keep = 'language=zh-CN' }
    @{ n = 'fr'; ini = 'language=fr'; env = $menu; want = @(($ok -f 'fr')); not = @('menu language: font'); keep = 'language=fr' }
    @{ n = 'it'; ini = 'language=it'; env = $menu; want = @(($ok -f 'it')); not = @('menu language: font'); keep = 'language=it' }
    @{ n = 'es'; ini = 'language=es'; env = $menu; want = @(($ok -f 'es')); not = @('menu language: font'); keep = 'language=es' }
    @{ n = 'pt-BR'; ini = 'language=pt-BR'; env = $menu; want = @(($ok -f 'pt-BR')); not = @('menu language: font'); keep = 'language=pt-BR' }
    @{ n = 'ko'; ini = 'language=ko'; env = $menu; want = @(($ok -f 'ko'), 'menu language: font (malgun|gulim)'); not = @(); keep = 'language=ko' }
    @{ n = 'zh-TW'; ini = 'language=zh_TW'; env = $menu; want = @(($ok -f 'zh-TW'), 'menu language: font msjh'); not = @(); keep = 'language=zh-TW' } # as .po editors write it
    # unknown code, no font: English menu, the setting is kept
    @{ n = 'bogus'; ini = 'language=xx'; env = $menu; want = @("'xx' not found, using English"); not = @(); keep = 'language=xx' }
    @{ n = 'nofont'; ini = 'language=ja'; env = (M @{ RELINK_TEST_NOFONT = '1' }); want = @('no usable font for ja'); not = @(); keep = 'language=ja' }
    # files next to the mod: one replaces a built-in language, one adds one, a broken one leaves the built-in one alone
    @{ n = 'extern'; ini = 'language=de'; file = @{ 'relink_hook_lang_de.po' = ($po -f 'de', 'Test') }; env = $menu; want = @('menu language: de \(1 texts, 0 machine'); not = @(); keep = 'language=de' }
    @{ n = 'case'; ini = 'language=de'; file = @{ 'relink_hook_lang_de.po' = ($po -f 'DE', 'Test') }; env = $menu; want = @('menu language: de \(1 texts, 0 machine'); not = @(); keep = 'language=de' }
    @{ n = 'extra'; ini = 'language=qq'; file = @{ 'relink_hook_lang_qq.po' = ($po -f 'qq', 'Test') }; env = $menu; want = @('menu language: qq \(1 texts'); not = @(); keep = 'language=qq' }
    @{ n = 'badfile'; ini = 'language=de'; file = @{ 'relink_hook_lang_de.po' = 'nonsense' }; env = $menu; want = @('is not a usable language file', ($ok -f 'de')); not = @(); keep = 'language=de' }
    # every language twice, English in between: fonts are loaded once, ids stay the same
    @{ n = 'cycle'; ini = ''; env = (M @{ RELINK_TEST_LANGSEQ = '20:de,30:ja,40:zh-CN,50:en,60:de,65:ja,70:xx,75:ja,80:zh-CN' }); want = @(($ok -f 'de'), ($ok -f 'ja'), ($ok -f 'zh-CN'), 'menu language: English'); not = @(); keep = 'language=zh-CN'; fonts = 4 }
    # a failure must be shown as one (red, with what to do) although its text is translated; report in English
    @{ n = 'fail'; ini = 'language=ja'; up = 'mode=dlss'; env = (M @{ RELINK_TEST_FAIL_DLSS = '2'; RELINK_TEST_REPORT = '85' }); want = @('test: problem report saved', 'menu status: failure'); not = @('menu status: fine'); keep = 'language=ja'; report = @('menu language: ja', 'DLSS: DLSS: NGX init failed \(0xBAD00001\) - NVIDIA RTX GPU and driver required') }
    # DLSS file missing: a failure too. Rejected game build, wrapped DirectX 11: no upscaler status, only the red reason
    @{ n = 'nodll'; ini = ''; up = 'mode=dlss'; nodll = 1; env = $menu; want = @('DLSS: not used because', 'menu status: failure'); not = @(); keep = 'mode=dlss' }
    @{ n = 'build'; ini = ''; up = 'mode=fsr'; env = (M @{ RELINK_TEST_BUILD_MISMATCH = '1' }); want = @('menu status: off'); not = @('menu status: f'); keep = 'mode=fsr' }
    @{ n = 'wrapped'; ini = ''; up = 'mode=xess'; env = (M @{ RELINK_TEST_WRAPPED = '1' }); want = @('menu status: off'); not = @('menu status: failure'); keep = 'mode=xess' }
    # every tab and the advanced options, with the longest language
    @{ n = 'tab_frame'; ini = 'language=de'; up = 'mode=dlss'; env = (M @{ RELINK_TEST_TAB = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=dlss' }
    @{ n = 'tab_menu'; ini = 'language=de'; up = 'mode=dlss'; env = (M @{ RELINK_TEST_TAB = '2' }); want = @($ok -f 'de'); not = @(); keep = 'mode=dlss' }
    @{ n = 'tab_help'; ini = 'language=de'; up = 'mode=dlss'; env = (M @{ RELINK_TEST_TAB = '3' }); want = @($ok -f 'de'); not = @(); keep = 'mode=dlss' }
    @{ n = 'adv_dlss'; ini = 'language=de'; up = 'mode=dlss'; env = (M @{ RELINK_TEST_ADVANCED = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=dlss' }
    @{ n = 'adv_fsr'; ini = 'language=de'; up = 'mode=fsr'; env = (M @{ RELINK_TEST_ADVANCED = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=fsr' }
    @{ n = 'adv_xess'; ini = 'language=de'; up = 'mode=xess'; env = (M @{ RELINK_TEST_ADVANCED = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=xess' }
    @{ n = 'taa'; ini = 'language=de'; up = 'mode=taa'; env = (M @{ RELINK_TEST_ADVANCED = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=taa' }
    @{ n = 'off'; ini = 'language=de'; up = 'mode=off'; env = (M @{ RELINK_TEST_ADVANCED = '1' }); want = @($ok -f 'de'); not = @(); keep = 'mode=off' }
    # text size 200 % in a 1080p window: stays on the screen
    @{ n = 'big'; ini = "language=de`r`ntext_size=200"; up = "mode=fsr`r`nauto_resolution=1"; env = (M @{ RELINK_TEST_OFFSCREEN = '1'; RELINK_TEST_ADVANCED = '1' }); want = @('moved back inside the 1920x1080 screen'); not = @(); keep = 'text_size=200' }
)
$all = 'RELINK_HOOK_MENU', 'RELINK_HOOK_SNAPSHOT', 'RELINK_TEST_FRAMES', 'RELINK_TEST_NOFONT', 'RELINK_TEST_LANGSEQ', 'RELINK_TEST_FAIL_DLSS', 'RELINK_TEST_REPORT', 'RELINK_TEST_TAB', 'RELINK_TEST_ADVANCED', 'RELINK_TEST_OFFSCREEN', 'RELINK_TEST_BUILD_MISMATCH', 'RELINK_TEST_WRAPPED'
function Start-Case($c) {
    $d = Join-Path $Dir $c.n
    if (Test-Path $d) { Get-ChildItem $d -File | Remove-Item } else { New-Item -ItemType Directory $d | Out-Null }
    Copy-Item (Join-Path $Dir 'fake_game.exe'), (Join-Path $Bin 'dev\dinput8.dll'), (Join-Path $Bin 'nvngx_dlss.dll') $d
    if ($c.nodll) { Remove-Item "$d\nvngx_dlss.dll" }
    if ($c.ini -or $c.up) { [IO.File]::WriteAllText("$d\relink_hook.ini", "[menu]`r`n$($c.ini)`r`n[upscaler]`r`n$($c.up)`r`n", $utf8) }
    if ($c.file) { foreach ($f in $c.file.Keys) { [IO.File]::WriteAllText("$d\$f", $c.file[$f], $utf8) } }
    foreach ($e in $all) { [Environment]::SetEnvironmentVariable($e, $c.env[$e]) }
    $env:FAKE_ADAPTER = 'NVIDIA'
    $c.p = Start-Process "$d\fake_game.exe" 'jit' -WorkingDirectory $d -NoNewWindow -PassThru -RedirectStandardOutput "$d\stdout.txt"
    $null = $c.p.Handle; $c.d = $d
}
for ($i = 0; $i -lt $cases.Count; $i += 4) {
    $batch = $cases[$i..([math]::Min($i + 3, $cases.Count - 1))]
    foreach ($c in $batch) { Start-Case $c }
    foreach ($c in $batch) {
        $bad = @()
        if (-not $c.p.WaitForExit(60000)) { Stop-Process -Id $c.p.Id -Force; $bad += 'timeout' } elseif ($c.p.ExitCode -ne 0) { $bad += "exit code $($c.p.ExitCode)" }
        $log = [IO.File]::ReadAllText("$($c.d)\relink_hook.log"); $ini = [IO.File]::ReadAllText("$($c.d)\relink_hook.ini")
        if (-not $log.Contains('[game exited normally]')) { $bad += 'did not exit normally' }
        foreach ($w in $c.want) { if ($log -notmatch $w) { $bad += "missing /$w/" } }
        foreach ($w in @($c.not) + 'exception 0x', 'id of .* changed', 'texts refused') { if ($w -and $log -match $w) { $bad += "found /$w/" } }
        if ($ini -notmatch "(?m)^$([regex]::Escape($c.keep))\r?$") { $bad += "ini lacks $($c.keep)" }
        if ($c.fonts) { $k = [regex]::Matches($log, 'menu language: font ').Count; if ($k -gt $c.fonts) { $bad += "$k fonts loaded, at most $($c.fonts) expected" } }
        if ($c.report) { $r = [IO.File]::ReadAllText("$($c.d)\relink_hook_report.txt"); foreach ($w in $c.report) { if ($r -notmatch $w) { $bad += "report lacks /$w/" } } }
        if ($bad) { $fail++; Write-Output "$($c.n): FAIL - $($bad -join '; ')" } else { Write-Output "$($c.n): PASS" }
    }
}
if ($fail) { Write-Output "LANGUAGE TESTS: $fail FAILED"; exit 1 }
Write-Output 'LANGUAGE TESTS: ALL PASSED'
exit 0
