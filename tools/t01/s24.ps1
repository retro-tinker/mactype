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

# 1. S-24 b の 4 つの道（おかしい幅をわざと返す）。--rounds = モード + 1、+10 で文字番号
foreach ($q in 1, 2, 3, 4, 5, 11, 12, 13, 14, 15) {
    foreach ($who in 'gdi', 'base', 'head') {
        $mode = if ($who -eq 'gdi') { 'plaininject' } else { 'inject' }
        $dll = if ($who -eq 'gdi') { $dlls['base'] } else { $dlls[$who] }
        $out = & $Tool @(@('--dll', $dll, '--no-gdi-check', '--speed', $mode, '--rounds', "$q") + $FontArgs)
        Write-Host ("INJRUN q{0} {1} exit {2} | {3}" -f $q, $who, $LASTEXITCODE, (($out | Where-Object { $_ -match '^INJ|^FAIL|^  #00' } | Select-Object -First 1)))
    }
}
# 1b. lpDx が NULL なのに ETO_PDY
foreach ($who in 'gdi', 'base') {
    for ($q = 1; $q -le 10; $q++) {
        $out = & $Tool @(@('--dll', $dlls['base'], '--no-gdi-check', '--speed', $(if ($who -eq 'gdi') { 'plainpdynull' } else { 'pdynull' })) + $FontArgs)
        Write-Host ("PDYRUN {0} exit {1} | {2}" -f $who, $LASTEXITCODE, (($out | Where-Object { $_ -match '^INJ|^  #00' } | Select-Object -First 1)))
    }
}

# 2. MacType あり。素のままの base（directwrite）と head（S-24 の修正入り）を、同じ回数ずつ、先後を入れ替えながら
$shown = @{}
for ($i = 1; $i -le $Runs; $i++) {
    foreach ($mode in @('sweepapp')) {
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
