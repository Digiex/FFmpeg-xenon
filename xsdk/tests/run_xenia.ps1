<#
.SYNOPSIS
Runs the staged check (build_check.sh's stage folder, copied to Windows) in xenia-edge and prints its log.

.DESCRIPTION
xenia runs --unattended, so a guest crash ends the run instead of waiting on a dialog, with its own storage root
beside the stage, so it doesn't share state with other xenia runs. xsdk titles need --writable_code_segments. The
title's log, ffcheck.log, is copied next to the stage as ffcheck-xenia.log. Xenia's speed says nothing about the
console's: its fps are not evidence.

  pwsh xsdk/tests/run_xenia.ps1 -Stage C:\path\to\stage [-Xenia C:\...\xenia_edge.exe] [-Seconds 3600] [-Gui]
#>
param(
    [Parameter(Mandatory)] [string]$Stage,
    [string]$Xenia = 'C:\Proj\xenia-edge\build\bin\Windows\Release\xenia_edge.exe',
    [int]$Seconds = 3600,
    [switch]$Gui
)
$ErrorActionPreference = 'Stop'
$Stage = (Resolve-Path $Stage).Path
$root = Join-Path (Split-Path $Stage) 'xenia-storage'
New-Item -ItemType Directory -Force $root | Out-Null
$log = Join-Path (Split-Path $Stage) 'xenia.log'
foreach ($old in @($log, (Join-Path $Stage 'ffcheck.log'))) { if (Test-Path $old) { Remove-Item $old -Force } }
Get-ChildItem -Path $root -Recurse -Filter 'ffcheck.log' -ErrorAction SilentlyContinue | Remove-Item -Force
$xex = Join-Path $Stage 'ffcheck.xex'
$arguments = @('--unattended=true', "--disable_ui=$(-not $Gui)".ToLower(), '--writable_code_segments=true',
    '--allow_game_relative_writes=true', "--storage_root=`"$root`"", "--log_file=`"$log`"", '--flush_log=true',
    "`"$xex`"")
$process = Start-Process -FilePath $Xenia -ArgumentList $arguments -RedirectStandardOutput 'NUL' -PassThru
$null = $process.Handle
if (-not $process.WaitForExit($Seconds * 1000)) {
    Write-Warning "xenia: still running after $Seconds s; stopping it"
    Stop-Process -Id $process.Id -Force
} elseif ($process.ExitCode) {
    Write-Warning "xenia: exited with code $($process.ExitCode) (crashed?)"
}
$titleLog = @((Join-Path $Stage 'ffcheck.log')) + @(Get-ChildItem -Path $root -Recurse -Filter 'ffcheck.log' -ErrorAction SilentlyContinue | ForEach-Object FullName) |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $titleLog) { throw "no ffcheck.log; see $log" }
$copy = Join-Path (Split-Path $Stage) 'ffcheck-xenia.log'
Copy-Item $titleLog $copy -Force
Get-Content $copy
