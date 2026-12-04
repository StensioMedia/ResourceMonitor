# Exercise the real installers only on the fresh, disposable VM allocated by CI.
param([Parameter(Mandatory)][string]$Fixtures)
$ErrorActionPreference = 'Stop'
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted') { throw 'A disposable hosted runner is required.' }
$vendor = (Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0' -Name VendorIdentifier).VendorIdentifier
if ($vendor -ne 'GenuineIntel') { throw "Setup requires an Intel test runner, found $vendor." }

$exe = Join-Path $env:ProgramFiles 'ResourceMonitor\ResourceMonitor.exe'
function Invoke-Setup([string]$Name) {
    $file = (Resolve-Path (Join-Path $Fixtures $Name)).Path
    $setup = Start-Process -FilePath $file -ArgumentList /S -PassThru -Wait
    if ($setup.ExitCode -ne 0) { throw "$Name failed: $($setup.ExitCode)" }
    if (!(Test-Path -LiteralPath $exe)) { throw "$Name did not install ResourceMonitor." }
    $task = Get-ScheduledTask -TaskName ResourceMonitor -TaskPath '\'
    if ($task.Principal.RunLevel -ne 'Highest' -or $task.Actions.Execute.Trim('"') -ine $exe) {
        throw "$Name did not create an elevated task for its protected default installation."
    }
}

if ((Get-Service PawnIO -ErrorAction SilentlyContinue) -or (Test-Path -LiteralPath $exe)) {
    throw 'Test requires a clean machine.'
}
Invoke-Setup 'wrong-hash.exe'
if (Get-Service PawnIO -ErrorAction SilentlyContinue) { throw 'Hash mismatch did not stop setup.' }
Invoke-Setup 'valid.exe'
if (!(Get-Service PawnIO -ErrorAction SilentlyContinue)) { throw 'Verified PawnIO was not installed.' }
