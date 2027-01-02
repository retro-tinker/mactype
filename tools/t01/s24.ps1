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
foreach ($mode in 'gdiext', 'gdiextlock', 'gdiapp') {
    $shown = 0
    for ($i = 1; $i -le $Runs; $i++) {
        $a = @('--dll', $dlls['head'], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', $mode) + $FontArgs
        $out = & $Tool @a
        Add "$mode runs"
        $w = $out | Where-Object { $_ -match '^GDI APP wrong' } | Select-Object -Last 1
        if ($w -match '(\d+)$') { Add "$mode app-wrong" $Matches[1] }
        if ($LASTEXITCODE -ne 0) { Add "$mode exit!=0"; Write-Host "BAD $mode $i exit $LASTEXITCODE"; $out | Write-Host }
        $c = $out | Where-Object { $_ -match '^GDI COUNT' } | Select-Object -Last 1
        if ($c -match 'calls (\d+) wild (\d+) plausible (\d+) false (\d+) late (\d+) cwcalls (\d+) cwbad (\d+)') {
            $n = 1; foreach ($f in 'calls', 'wild', 'plausible', 'false', 'late', 'cwcalls', 'cwbad') { Add "$mode $f" $Matches[$n]; $n++ }
            $c -match 'wild (\d+) plausible (\d+) false (\d+) late (\d+) cwcalls (\d+) cwbad (\d+)' | Out-Null
            if ([int]$Matches[1] + [int]$Matches[2] + [int]$Matches[6]) { Add "$mode badruns"; if ($shown++ -lt 4) { $out | Where-Object { $_ -match '^GDI' } | Write-Host } }
        }
    }
}

# 2. MacType あり。素のままの base（directwrite）と head（S-24 の修正入り）を、同じ回数ずつ、先後を入れ替えながら
$shown = @{}
for ($i = 1; $i -le $Runs; $i++) {
    foreach ($mode in 'sweepsame', 'sweepapp') {
        if ($mode -eq 'sweepapp' -and $i -gt 100) { continue }
        $order = if ($i % 2) { 'base', 'head' } else { 'head', 'base' }
        foreach ($label in $order) {
            $a = @('--dll', $dlls[$label], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', $mode) + $FontArgs
            $out = & $Tool @a
            $code = $LASTEXITCODE
            $key = "$mode $label"
            Add "$key runs"
            if ($code -ne 0) { Add "$key crash" }
            $pix = 0
            foreach ($l in $out) { if ($l -match '^PIXELS round (\d+) bad (\d+)') { Add "$key pixbad-round$($Matches[1])" $Matches[2]; $pix += [int]$Matches[2] } }
            if ($pix) { Add "$key runs-with-bad-pixels" }
            if ($code -ne 0 -or $pix) {
                Add "$key runs-bad"
                $shown[$key] = [int]$shown[$key] + 1
                if ($shown[$key] -le 3 -or $label -eq 'head') {
                    Write-Host "==== $key run $i exit $code badpixels $pix"
                    $out | Where-Object { $_ -match '^CRASH|^  (access|round|#0)|^PIX|^FAIL' } | Write-Host
                }
            }
        }
    }
}
Write-Host "==== TOTAL"
$stat.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host ("STAT {0} = {1}" -f $_.Name, $_.Value) }
exit 0
