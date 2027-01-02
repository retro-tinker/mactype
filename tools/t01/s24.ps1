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
foreach ($mode in 'gdiext', 'gdiextlock') {
    $shown = 0
    for ($i = 1; $i -le $Runs; $i++) {
        $a = @('--dll', $dlls['base'], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', $mode) + $FontArgs
        $out = & $Tool @a
        Add "$mode runs"
        if ($LASTEXITCODE -ne 0) { Add "$mode exit!=0"; Write-Host "BAD $mode $i exit $LASTEXITCODE"; $out | Write-Host }
        $c = $out | Where-Object { $_ -match '^GDIEXT COUNT \S+ calls (\d+) bad (\d+) false (\d+) retryBad (\d+)' }
        if ($c -and $c -match 'calls (\d+) bad (\d+) false (\d+) retryBad (\d+)') {
            Add "$mode calls" $Matches[1]; Add "$mode badcalls" $Matches[2]; Add "$mode false" $Matches[3]; Add "$mode retryBad" $Matches[4]
            if ([int]$Matches[2] -gt 0) { Add "$mode badruns"; if ($shown++ -lt 3) { $out | Where-Object { $_ -match '^GDIEXT|^    ' } | Write-Host } }
        }
    }
}

# 2. MacType あり。base = 素のまま、head = 目印で埋める
$shownEv = @{ base = 0; head = 0 }
for ($i = 1; $i -le $Runs; $i++) {
    $order = if ($i % 2) { 'base', 'head' } else { 'head', 'base' }
    foreach ($label in $order) {
        $a = @('--dll', $dlls[$label], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', 'sweepsame') + $FontArgs
        $out = & $Tool @a
        $code = $LASTEXITCODE
        Add "$label runs"
        if ($code -ne 0) { Add "$label crash" }
        $ev = @($out | Where-Object { $_ -match '^S24 EVENT' }).Count
        if ($ev) { Add "$label runs-with-event" }
        if ($code -ne 0 -and -not $ev) { Add "$label crash-without-event" }
        $pix = 0
        foreach ($l in $out) { if ($l -match '^PIXELS round (\d+) bad (\d+)') { Add "$label pixbad-round$($Matches[1])" $Matches[2]; $pix += [int]$Matches[2] } }
        if ($pix) { Add "$label runs-with-bad-pixels"; if (-not $ev) { Add "$label bad-pixels-without-event" } }
        if ($code -ne 0 -or $ev -or $pix) {
            $shownEv[$label]++
            if ($shownEv[$label] -le 12 -or ($code -ne 0 -and -not $ev)) {
                Write-Host "==== $label run $i exit $code events $ev badpixels $pix"
                $out | Where-Object { $_ -match '^S24|^    |^CRASH|^  |^PIXELS' -and $_ -notmatch '^  STK' } | Write-Host
            }
        }
        $c = $out | Where-Object { $_ -match '^S24 COUNT' } | Select-Object -Last 1
        if ($c -match 'calls (\d+) badExtent (\d+) extentFalse (\d+) badLeft (\d+) badGdi32x (\d+) badX (\d+) widthMismatch (\d+)') {
            Add "$label calls" $Matches[1]; Add "$label badExtent" $Matches[2]; Add "$label extentFalse" $Matches[3]
            Add "$label badLeft" $Matches[4]; Add "$label badGdi32x" $Matches[5]; Add "$label badX" $Matches[6]; Add "$label widthMismatch" $Matches[7]
        }
    }
}
Write-Host "==== TOTAL"
$stat.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host ("STAT {0} = {1}" -f $_.Name, $_.Value) }
exit 0
