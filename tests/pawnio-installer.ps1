# Exercise the real installers only on the fresh, disposable VM allocated by CI.
param([Parameter(Mandatory)][string]$Fixtures)
$ErrorActionPreference = 'Stop'
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted') { throw 'A disposable hosted runner is required.' }
$driverKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\PawnIO'
$exe = Join-Path $env:ProgramFiles 'ResourceMonitor\ResourceMonitor.exe'
function Invoke-Setup([string]$Name) {
    $file = (Resolve-Path (Join-Path $Fixtures $Name)).Path
    $setup = Start-Process -FilePath $file -ArgumentList /S -PassThru -Wait
    if ($setup.ExitCode -ne 0) { throw "$Name failed: $($setup.ExitCode)" }
    $log = Join-Path (Split-Path $exe) 'pawnio-test.ini'
    if (!(Test-Path -LiteralPath $log)) { throw "$Name did not enter the driver section." }
    Get-Content -LiteralPath $log | Write-Host
    $expected = if ($Name -eq 'wrong-hash.exe') { 2 } else { 0 }
    if (!(Select-String -Quiet -LiteralPath $log -Pattern "^ExitCode=$expected`$")) { throw "$Name verification result was unexpected." }
    if ($expected -eq 2 -and !(Select-String -Quiet -LiteralPath $log -SimpleMatch 'SHA-256 mismatch')) {
        throw 'Negative setup must reach the digest comparison.'
    }
    if (!(Test-Path -LiteralPath $exe)) { throw "$Name did not install ResourceMonitor." }
    $task = Get-ScheduledTask -TaskName ResourceMonitor -TaskPath '\'
    if ($task.Principal.RunLevel -ne 'Highest' -or $task.Actions.Execute.Trim('"') -ine $exe) {
        throw "$Name did not create an elevated task for its protected default installation."
    }
}

if ((Test-Path -LiteralPath $driverKey) -or (Test-Path -LiteralPath $exe)) {
    throw 'Test requires a clean machine.'
}
Invoke-Setup 'wrong-hash.exe'
if (Test-Path -LiteralPath $driverKey) { throw 'Hash mismatch did not stop setup.' }
Invoke-Setup 'valid.exe'
if (!(Test-Path -LiteralPath $driverKey)) { throw 'Verified PawnIO was not installed.' }
if ((Get-ItemPropertyValue -LiteralPath $driverKey -Name Type) -ne 1) { throw 'Expected a kernel driver.' }
