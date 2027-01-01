#Requires -Version 7
# 使い捨て（test/p05-speed。マージしない）: P-05 の複数スレッドの速度を、条件を分けて base / head 交互に測る。
param(
    [Parameter(Mandatory)] [string] $Tool,
    [Parameter(Mandatory)] [string] $BaseDll,
    [Parameter(Mandatory)] [string] $HeadDll,
    [Parameter(Mandatory)] [string] $OutDir,
    [int] $Runs = 60,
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
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Default.ini') -Destination $dir -Force
    [IO.File]::WriteAllText((Join-Path $dir 'MacType.ini'), "[General]`r`nAlternativeFile=$(Join-Path $dir 'Default.ini')`r`n", [Text.Encoding]::Unicode)
    $dlls[$x[0]] = Join-Path $dir (Split-Path -Leaf $x[1])
}
$bad = 0
for ($i = 1; $i -le $Runs; $i++) {
    foreach ($mode in @('sweepsame')) {
        # 順番の影響を消すため、1 回ごとに base と head の先後を入れ替える
        $order = if ($i % 2) { 'base', 'head' } else { 'head', 'base' }
        foreach ($label in $order) {
            $a = @('--dll', $dlls[$label], '--no-gdi-check', '--threads', '8', '--rounds', '20', '--speed', $mode) + $FontArgs
            $out = & $Tool @a
            if ($LASTEXITCODE -ne 0) { $bad++; Write-Host "BAD $label $mode $i exit $LASTEXITCODE"; $out | Where-Object { $_ -notmatch '^#' } | Write-Host }
            $out | Where-Object { $_ -match '^SPEED ' } | ForEach-Object { Write-Host "R $i $label $_" }
        }
    }
}
Write-Host "bad runs: $bad"
if ($bad) { exit 0 }
exit 0
