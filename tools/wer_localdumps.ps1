# Blackwall - WER LocalDumps for blackwall.exe (i316).
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The terminating guest fault's in-process report does not always reach disk,
# and the Windows Error Reporting record the Event Log keeps names only the
# exception code and address. WER LocalDumps makes WER itself write a full
# user-mode dump next to that record, whatever killed the process.
#
# This needs an elevated shell (the key lives under HKLM); the runner's own
# self-minidump in src/runtime/crash_report.cpp is the registry-free path that
# works without it and is what the i316 boot repro used.
#
# Usage (from an elevated PowerShell):
#   tools/wer_localdumps.ps1            # enable
#   tools/wer_localdumps.ps1 -Disable   # remove the per-app key
#   tools/wer_localdumps.ps1 -Check     # show the current state, change nothing
#
# A dump lands in DumpFolder as blackwall.exe.<pid>.dmp; the default is
# %LOCALAPPDATA%\CrashDumps unless -DumpFolder names another directory.
param(
    [switch]$Disable,
    [switch]$Check,
    [string]$DumpFolder = "$env:LOCALAPPDATA\CrashDumps"
)

$ErrorActionPreference = 'Stop'
$Key = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\blackwall.exe'

if ($Check) {
    if (Test-Path $Key) {
        Write-Output "enabled: $Key"
        Get-ItemProperty -Path $Key | Select-Object DumpFolder, DumpType, DumpCount | Format-List
    } else {
        Write-Output "not enabled: no per-app key at $Key"
    }
    return
}

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::Current
        ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Error 'This writes under HKLM and needs an elevated shell. The in-process self-minidump (BLACKWALL_MINIDUMP_DIR) needs no elevation.'
}

if ($Disable) {
    if (Test-Path $Key) {
        Remove-Item -LiteralPath $Key -Recurse
        Write-Output "removed: $Key"
    } else {
        Write-Output "nothing to remove: $Key absent"
    }
    return
}

New-Item -Path $Key -Force | Out-Null
Set-ItemProperty -Path $Key -Name DumpFolder -Value $DumpFolder -Type ExpandString
# DumpType 2 is the full user-mode dump; the guest image and the driver modules
# both have to be in it for the stack to resolve against the PDBs.
Set-ItemProperty -Path $Key -Name DumpType -Value 2 -Type DWord
Set-ItemProperty -Path $Key -Name DumpCount -Value 5 -Type DWord
New-Item -Path $DumpFolder -ItemType Directory -Force | Out-Null
Write-Output "enabled: $Key"
Write-Output "dumps:   $DumpFolder (DumpType=2 full, count=5)"
