#Requires -Version 7
# 使い捨て（test/s24-trace。マージしない）: S-25 の確認。おかしい lpDx で落ちないこと、端で見切れる文字の画素が変わらないこと。
param(
    [Parameter(Mandatory)] [string] $Tool,
    [Parameter(Mandatory)] [string] $BaseDll,
    [Parameter(Mandatory)] [string] $HeadDll,
    [Parameter(Mandatory)] [string] $MutRDll,
    [Parameter(Mandatory)] [string] $MutLDll,
    [Parameter(Mandatory)] [string] $OutDir,
    [string[]] $FontArgs = @()
)
$ErrorActionPreference = 'Stop'
$FontArgs = @($FontArgs | Where-Object { $_ })
$OutDir = [IO.Path]::GetFullPath($OutDir)
$ini = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'Default.ini'))
function Vary([string]$general, [string]$tail) {
    $t = $ini
    foreach ($kv in ($general -split ';' | Where-Object { $_ })) {
        $k = ($kv -split '=')[0]
        $t = [regex]::Replace($t, "(?m)^$k=.*\r?\n", '')
        $t = [regex]::Replace($t, '(?m)^\[General\]\r?\n', "[General]`r`n$kv`r`n")
    }
    return $t + "`r`n" + $tail
}
# 描き方ごとの設定
$variants = [ordered]@{
    'def'     = Vary '' ''                                  # けんじさんの Default.ini のまま（LCD）
    'shadowL' = Vary 'Shadow=-4,2,4' ''                     # 影が左にずれる = 作業用ビットマップの左端で見切れる
    'shadowR' = Vary 'Shadow=9,-2,4' ''
    'gray'    = Vary 'AntiAliasMode=0' ''
    'graysh'  = Vary 'AntiAliasMode=0;Shadow=-4,2,4' ''
    'color'   = Vary 'Shadow=-4,2,4' "[Experimental]`r`nColorFont=1`r`n"
    'ggo'     = Vary 'FontLoader=1;Shadow=-4,2,4' ''
}
$src = [ordered]@{ base = $BaseDll; head = $HeadDll; mutR = $MutRDll; mutL = $MutLDll }
$dll = @{}
foreach ($v in $variants.Keys) { foreach ($who in $src.Keys) {
    $dir = Join-Path $OutDir "dll-$who-$v"
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item -LiteralPath $src[$who] -Destination $dir -Force
    $pdb = [IO.Path]::ChangeExtension($src[$who], '.pdb')
    if ($who -in 'base', 'head' -and (Test-Path -LiteralPath $pdb)) { Copy-Item -LiteralPath $pdb -Destination $dir -Force }
    [IO.File]::WriteAllText((Join-Path $dir 'Default.ini'), $variants[$v], [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText((Join-Path $dir 'MacType.ini'), "[General]`r`nAlternativeFile=$(Join-Path $dir 'Default.ini')`r`n", [Text.Encoding]::Unicode)
    $dll["$who-$v"] = Join-Path $dir (Split-Path -Leaf $src[$who])
} }

# 1. 端で見切れる文字
$keep = @{}
foreach ($v in $variants.Keys) {
    $res = @{}
    foreach ($who in $src.Keys) {
        $out = & $Tool @(@('--dll', $dll["$who-$v"], '--no-gdi-check', '--speed', 'edge') + $FontArgs)
        $code = $LASTEXITCODE
        $res[$who] = @($out | Where-Object { $_ -match '^EDGE ' })
        if ($code -ne 0) { Write-Host "EDGECRASH $v $who exit $code"; $out | Where-Object { $_ -match '^CRASH|^FAIL|^  (access|#0)' } | Write-Host }
        if ($who -eq 'base') { Write-Host "EDGEINFO $v $($out | Where-Object { $_ -match '^EDGETOTAL' })" }
    }
    $keep[$v] = $res['base']
    foreach ($who in 'head', 'mutR', 'mutL') {
        $diff = @(); $a = $res['base']; $b = $res[$who]
        for ($i = 0; $i -lt [Math]::Max($a.Count, $b.Count); $i++) { if ($a[$i] -cne $b[$i]) { $diff += "$($a[$i]) => $($b[$i])" } }
        $by = ($diff | ForEach-Object { ($_ -split ' ')[1] } | Group-Object | ForEach-Object { "$($_.Name)=$($_.Count)" }) -join ' '
        Write-Host "EDGERESULT $v base-vs-$who cases $($a.Count)/$($b.Count) different $($diff.Count) $by"
        if ($who -eq 'head') { $diff | Select-Object -First 10 | ForEach-Object { Write-Host "  DIFF $_" } }
    }
}
foreach ($v in $variants.Keys) {   # 設定が本当に効いているか: def と違うケースの数
    $n = 0; $e = 0; for ($i = 0; $i -lt $keep['def'].Count; $i++) { if ($keep['def'][$i] -cne $keep[$v][$i]) { $n++; if ($keep['def'][$i] -match 'Emoji') { $e++ } } }
    $s = 0; for ($i = 0; $i -lt $keep[$v].Count; $i++) { if ($keep[$v][$i] -cne $keep['shadowL'][$i] -and $keep[$v][$i] -match 'Emoji') { $s++ } }
    Write-Host "EDGEVARIANT $v differs from def in $n cases (emoji $e), emoji cases that differ from shadowL $s"
}

# 1b. プロセスで最初の描画が、回ごとに揺れるか（base だけでも起きるか）
foreach ($v in 'def', 'ggo') {
    $tally = @{}
    for ($i = 1; $i -le 200; $i++) { foreach ($who in $(if ($i % 2) { 'base', 'head' } else { 'head', 'base' })) {
        $l = [string]((& $Tool @(@('--dll', $dll["$who-$v"], '--no-gdi-check', '--speed', 'first') + $FontArgs)) | Where-Object { $_ -match '^FIRST' })
        $tally["$who $l"] = [int]$tally["$who $l"] + 1
    } }
    $tally.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host "FIRSTRUN $v $($_.Value) x $($_.Name)" }
}

# 2. おかしい lpDx
$stat = @{}
function Add([string]$k, [int]$n = 1) { $script:stat[$k] = [int]$script:stat[$k] + $n }
function Bad([string]$v, [string]$who, [int]$q, [string]$tag) {
    $mode = if ($who -eq 'gdi') { 'plainbaddx' } else { 'baddx' }
    $d = if ($who -eq 'gdi') { $dll["base-$v"] } else { $dll["$who-$v"] }
    $out = & $Tool @(@('--dll', $d, '--no-gdi-check', '--speed', $mode, '--rounds', "$q") + $FontArgs)
    $code = $LASTEXITCODE
    Add "$tag $who runs"
    $t = ($out | Where-Object { $_ -match '^BADDX' } | Select-Object -First 1)
    if ($code -ne 0) {
        Add "$tag $who crash"
        $at = ($out | Where-Object { $_ -match '^  #00' } | Select-Object -First 1)
        if ($who -eq 'head' -or $tag -eq 'def76') { Write-Host "BADDXCRASH $tag $who exit $code | $t | $at" }
        if ($who -eq 'head') { $out | Where-Object { $_ -match '^CRASH|^  (access|#0)' } | Write-Host }
        return 'crash'
    }
    return [string]($out | Where-Object { $_ -match '^BADDX \d+ returned' })
}
$sets = @(,@('def76', 'def', '', 1, 76))
foreach ($s in $sets) {
    $env:BADFACE = $s[2]
    foreach ($q in $s[3]..$s[4]) {
        if ($s[0] -eq 'def76') { $null = Bad $s[1] 'gdi' $q $s[0] }
        $a = Bad $s[1] 'base' $q $s[0]
        $b = Bad $s[1] 'head' $q $s[0]
        if ($a -ne 'crash') { if ($a -cne $b) { Add "$($s[0]) base-alive-but-different"; Write-Host "BADDXDIFF $($s[0]) $a => $b" } else { Add "$($s[0]) base-alive-and-same" } }
    }
}
$env:BADFACE = ''
Write-Host "==== TOTAL"
$stat.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host ("STAT {0} = {1}" -f $_.Name, $_.Value) }
exit 0
