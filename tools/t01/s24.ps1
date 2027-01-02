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

# 0. 幅が特別になる設定（1 本だけ）: base と head で画素が同じか
$odd = @{}
foreach ($label in 'base', 'head') {
    $out = & $Tool @(@('--dll', $dlls[$label], '--no-gdi-check', '--speed', 'odd') + $FontArgs)
    Write-Host "ODDRUN $label exit $LASTEXITCODE"
    $odd[$label] = @($out | Where-Object { $_ -match '^ODD ' })
    if ($label -eq 'base' -or $LASTEXITCODE -ne 0) { $out | Where-Object { $_ -match '^ODD |^CRASH|^  (access|#0)' } | Write-Host }
}
$d = @(Compare-Object $odd['base'] $odd['head'])
Write-Host "ODDDIFF cases $($odd['base'].Count)/$($odd['head'].Count) differing lines $($d.Count)"
$d | ForEach-Object { Write-Host "ODDDIFF $($_.SideIndicator) $($_.InputObject)" }

# 0b. アプリの lpDx がおかしい場合（S-25）: 素の GDI、base、head
foreach ($who in 'gdi', 'base', 'head') {
    $mode = if ($who -eq 'gdi') { 'plainbaddx' } else { 'baddx' }
    $dll = if ($who -eq 'gdi') { $dlls['base'] } else { $dlls[$who] }
    for ($q = 1; $q -le 76; $q++) {
        $out = & $Tool @(@('--dll', $dll, '--no-gdi-check', '--speed', $mode, '--rounds', "$q") + $FontArgs)
        $code = $LASTEXITCODE
        Add "baddx $who runs"
        $t = ($out | Where-Object { $_ -match '^BADDX' } | Select-Object -First 1)
        if ($code -ne 0) {
            Add "baddx $who crash"
            $at = ($out | Where-Object { $_ -match '^  #00' } | Select-Object -First 1)
            Write-Host "BADDXCRASH $who exit $code | $t | $at"
        }
    }
}

# 1. GDI だけ（MacType の DLL を読まない）。S-24 b と同じ規則で測り直した成績
for ($i = 1; $i -le $Runs; $i++) {
    $out = & $Tool @(@('--dll', $dlls['head'], '--no-gdi-check', '--threads', '8', '--rounds', '2', '--speed', 'gdiapp') + $FontArgs)
    Add 'gdiapp runs'
    if ($LASTEXITCODE -ne 0) { Add 'gdiapp exit!=0' }
    $c = $out | Where-Object { $_ -match '^GDI REMEASURE' } | Select-Object -Last 1
    if ($c) { foreach ($x in [regex]::Matches($c, '(\w+) (\d+)')) { Add "gdiapp remeasure.$($x.Groups[1].Value)" $x.Groups[2].Value } }
    $c = $out | Where-Object { $_ -match '^GDI COUNT' } | Select-Object -Last 1
    if ($c -match 'calls (\d+) wild (\d+) plausible (\d+)') { Add 'gdiapp left-wild' $Matches[2]; Add 'gdiapp left-plausible' $Matches[3] }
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
