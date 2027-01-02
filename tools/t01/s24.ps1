#Requires -Version 7
# 使い捨て（test/s24-trace。マージしない）: S-24 が出る条件を繰り返し、落ちた瞬間と異常な値の記録を集める。
param(
    [Parameter(Mandatory)] [string] $Tool,
    [Parameter(Mandatory)] [string] $BaseDll,
    [Parameter(Mandatory)] [string] $HeadDll,
    [Parameter(Mandatory)] [string] $OutDir,
    [int] $Runs = 120,
    [string[]] $FontArgs = @()
)
$ErrorActionPreference = 'Stop'
$FontArgs = @($FontArgs | Where-Object { $_ })
$OutDir = [IO.Path]::GetFullPath($OutDir)
$dlls = [ordered]@{}
foreach ($x in @(@('base', $BaseDll), @('head', $HeadDll))) {
    $dir = Join-Path $OutDir "dll-$($x[0])"
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item -LiteralPath $x[1] -Destination $dir -Force
    $pdb = [IO.Path]::ChangeExtension($x[1], '.pdb')
    if (Test-Path -LiteralPath $pdb) { Copy-Item -LiteralPath $pdb -Destination $dir -Force }
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Default.ini') -Destination $dir -Force
    [IO.File]::WriteAllText((Join-Path $dir 'MacType.ini'), "[General]`r`nAlternativeFile=$(Join-Path $dir 'Default.ini')`r`n", [Text.Encoding]::Unicode)
    $dlls[$x[0]] = Join-Path $dir (Split-Path -Leaf $x[1])
}
$stat = @{}
function Add([string]$k, [int]$n = 1) { $script:stat[$k] = [int]$script:stat[$k] + $n }

# 1. GDI だけ（MacType の DLL を読まない）
foreach ($mode in 'gdiext', 'gdiextlock', 'gdimix', 'gdimixlock1', 'gdimixlock2') {
    $shown = 0
    for ($i = 1; $i -le $Runs; $i++) {
        $a = @('--dll', $dlls['head'], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', $mode) + $FontArgs
        $out = & $Tool @a
        Add "$mode runs"
        if ($LASTEXITCODE -ne 0) { Add "$mode exit!=0"; Write-Host "BAD $mode $i exit $LASTEXITCODE"; $out | Write-Host }
        $c = $out | Where-Object { $_ -match '^GDI COUNT' } | Select-Object -Last 1
        if ($c -match 'calls (\d+) wild (\d+) plausible (\d+) false (\d+) late (\d+) cwcalls (\d+) cwbad (\d+)') {
            $n = 1; foreach ($f in 'calls', 'wild', 'plausible', 'false', 'late', 'cwcalls', 'cwbad') { Add "$mode $f" $Matches[$n]; $n++ }
            $c -match 'wild (\d+) plausible (\d+) false (\d+) late (\d+) cwcalls (\d+) cwbad (\d+)' | Out-Null
            if ([int]$Matches[1] + [int]$Matches[2] + [int]$Matches[6]) { Add "$mode badruns"; if ($shown++ -lt 4) { $out | Where-Object { $_ -match '^GDI' } | Write-Host } }
        }
    }
}

# 2. MacType あり。S24_MODE: 0 素のまま / 1 GetTextExtentExPoint だけロック / 2 GetCharWidth32W も / 3 値を調べて呼び直す
$shownEv = @{}
for ($i = 1; $i -le $Runs; $i++) {
    $order = 0, 1, 2, 3
    for ($q = 0; $q -lt 4; $q++) {
        $m = $order[($q + $i) % 4]; $label = "mode$m"
        $env:S24_MODE = "$m"
        $a = @('--dll', $dlls['head'], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', 'sweepsame') + $FontArgs
        $out = & $Tool @a
        $code = $LASTEXITCODE
        Add "$label runs"
        if ($code -ne 0) { Add "$label crash" }
        $ev = @($out | Where-Object { $_ -match '^S24 EVENT' })
        foreach ($e in $ev) { Add "$label event[$(($e -replace '^S24 EVENT ', '') -replace ':.*$|,.*$', '')]" }
        $pix = 0
        foreach ($l in $out) { if ($l -match '^PIXELS round (\d+) bad (\d+)') { Add "$label pixbad-round$($Matches[1])" $Matches[2]; $pix += [int]$Matches[2] } }
        if ($pix) { Add "$label runs-with-bad-pixels"; if (-not $ev) { Add "$label bad-pixels-without-event" } }
        if ($code -ne 0 -and -not $ev) { Add "$label crash-without-event" }
        if ($code -ne 0 -or $ev -or $pix) {
            $shownEv[$label] = [int]$shownEv[$label] + 1
            if ($shownEv[$label] -le 10 -or ($code -ne 0 -and -not $ev)) {
                Write-Host "==== $label run $i exit $code events $($ev.Count) badpixels $pix"
                $out | Where-Object { $_ -match '^S24|^    (tid|raw|diff)|^CRASH|^  (access|round|#0)|^PIX' } | Write-Host
            }
        }
        $c = $out | Where-Object { $_ -match '^S24 COUNT' } | Select-Object -Last 1
        if ($c) { foreach ($x in [regex]::Matches($c, '(\w+) (\d+)')) { Add "$label n.$($x.Groups[1].Value)" $x.Groups[2].Value } }
    }
}
Write-Host "==== TOTAL"
$stat.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host ("STAT {0} = {1}" -f $_.Name, $_.Value) }
exit 0
