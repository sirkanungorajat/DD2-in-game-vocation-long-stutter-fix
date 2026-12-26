# Runs svdctest jobs in parallel, each with its own copy of the plugin (the log is written next to the DLL).
# Build first: python build.py --tests
# usage: runtests.ps1 -Small <small clip>,... -Big <1080p/4K clip>,... [-Old <older dll>] [-Set functional|stress]
param([string[]]$Small, [string[]]$Big, [string]$Old, [string]$Set = 'functional', [int]$Seconds = 45)
$here = Join-Path (Split-Path $PSScriptRoot) 'build'; $run = Join-Path $env:TEMP ("svdc_" + [guid]::NewGuid().ToString('N').Substring(0, 8))
function New-Case([string]$name, [string]$dll, [string[]]$testArgs, [string]$ini = '') {
    $d = Join-Path $run $name; New-Item -ItemType Directory -Force $d | Out-Null
    $plugin = 'none'; if ($dll) { Copy-Item $dll "$d\SkillVideoDeviceCache.dll"; $plugin = "$d\SkillVideoDeviceCache.dll"
        [IO.File]::WriteAllText("$d\SkillVideoDeviceCache.ini", "[SkillVideoDeviceCache]`r`nprewarm_delay_ms=100`r`n$ini") }
    $al = (@($plugin) + $testArgs | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $p = Start-Process "$here\svdctest.exe" -ArgumentList $al -PassThru -NoNewWindow -RedirectStandardOutput "$d\out.txt" -RedirectStandardError "$d\err.txt"; $null = $p.Handle
    [pscustomobject]@{ Name = $name; Dir = $d; P = $p }
}
$new = "$here\SkillVideoDeviceCache.dll"; $all = $Small + $Big; $c = @()
if ($Set -eq 'functional') {
    $c += New-Case 'baseline-no-plugin' '' (@('clips') + $all)
    $c += New-Case 'clips' $new (@('clips') + $all)
    $c += New-Case 'clips-cpu_decode-off' $new (@('clips') + $all) "cpu_decode=0`r`n"
    $c += New-Case 'clips-plugin-off' $new (@('clips') + $all) "enabled=0`r`n"
    $c += New-Case 'adapters-no-plugin' '' @('adapters', $Small[0])
    $c += New-Case 'adapters' $new @('adapters', $Small[0])
    $c += New-Case 'adapters-cpu_decode-off' $new @('adapters', $Small[0]) "cpu_decode=0`r`n"
    $c += New-Case 'unload' $new @('unload', $Small[0])
    $c += New-Case 'removed' $new @('removed', $Small[0]) "prewarm=0`r`n"
    if ($Old) { $c += New-Case 'OLD-unload' $Old @('unload', $Small[0]) }
} else {
    $c += New-Case 'stress' $new (@('stress', "$Seconds") + $Small)
    $c += New-Case 'stress-no-plugin' '' (@('stress', "$Seconds") + $Small)
}
$end = (Get-Date).AddSeconds($Seconds + 40)
foreach ($x in $c) { $left = [int]($end - (Get-Date)).TotalMilliseconds; if ($left -lt 1) { $left = 1 }
    if (-not $x.P.WaitForExit($left)) { $x.P.Kill(); $code = 'TIMEOUT' } else { $code = '0x{0:X}' -f $x.P.ExitCode }
    "=== $($x.Name): exit $code"; Get-Content "$($x.Dir)\out.txt", "$($x.Dir)\err.txt" }
"logs in $run"
