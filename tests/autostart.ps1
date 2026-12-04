# Run only on a disposable Windows machine. This test owns the app's autostart entries.
param([Parameter(Mandatory)][string]$PortableExe)
$ErrorActionPreference = 'Stop'
$PortableExe = (Resolve-Path -LiteralPath $PortableExe).Path
$folder = Join-Path $env:ProgramFiles "ResourceMonitor-ci-$PID"
$taskName = 'ResourceMonitor'
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'

function Invoke-Autostart([string]$Exe, [string]$Mode) {
    $proc = Start-Process -FilePath $Exe -ArgumentList "--autostart $Mode" -Wait -PassThru
    if ($proc.ExitCode -ne 0) { throw "Autostart $Mode failed ($($proc.ExitCode))" }
}

function Get-RunValue {
    (Get-ItemProperty -LiteralPath $run -Name $taskName -ErrorAction SilentlyContinue).ResourceMonitor
}

if ((Get-ScheduledTask -TaskPath '\' -TaskName $taskName -ErrorAction SilentlyContinue) -or
    (Get-RunValue) -or (Test-Path -LiteralPath $folder)) {
    throw 'Test requires an unused ResourceMonitor autostart configuration.'
}

try {
    New-Item -ItemType Directory -Path $folder | Out-Null
    $installed = Join-Path $folder 'ResourceMonitor.exe'
    Copy-Item -LiteralPath $PortableExe -Destination $installed
    # Match the ownership of a protected installation, independent of the runner's default owner.
    & icacls.exe $folder /setowner '*S-1-5-32-544' /T
    if ($LASTEXITCODE) { throw 'Could not set test installation ownership.' }
    $expectedSid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
    foreach ($attempt in 1..2) {
        Invoke-Autostart $installed on
        $task = Get-ScheduledTask -TaskName $taskName -TaskPath '\'
        $identity = $task.Principal.UserId
        $sid = if ($identity -like 'S-1-*') { $identity } else {
            ([System.Security.Principal.NTAccount]$identity).Translate([System.Security.Principal.SecurityIdentifier]).Value
        }
        if ($sid -ne $expectedSid.Value) { throw "Unexpected principal $identity." }
        if ($task.Principal.RunLevel -ne 'Highest' -or
            $task.Actions.Execute.Trim('"') -ine $installed -or
            $task.Principal.LogonType -ne 'Interactive' -or (Get-RunValue)) {
            throw 'Unexpected installed autostart configuration.'
        }
    }
    # Merely opening a second copy must leave this installed registration alone.
    $meter = Start-Process -FilePath $PortableExe -PassThru
    try {
        if (!$meter.WaitForInputIdle(10000)) { throw 'Meter did not initialize.' }
        $installedTask = Get-ScheduledTask -TaskName $taskName -TaskPath '\'
        if ($installedTask.Actions.Execute.Trim('"') -ine $installed -or (Get-RunValue)) {
            throw 'Opening a portable copy took over installed autostart.'
        }
    } finally {
        Start-Process -FilePath $PortableExe -ArgumentList '--quit' -Wait
    }
    # Recreate an elevated portable registration as written by 1.3.2.
    $legacy = New-ScheduledTaskAction -Execute ('"{0}"' -f $PortableExe) -Argument '--admin'
    Register-ScheduledTask -TaskPath '\' -TaskName $taskName -Action $legacy -User $identity -RunLevel Highest -Force
    $meter = Start-Process -FilePath $PortableExe -ArgumentList '--admin' -PassThru
    try {
        $deadline = (Get-Date).AddSeconds(30)
        while (!(Get-RunValue) -and !$meter.HasExited -and (Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 100
        }
        if (!(Get-RunValue)) { throw 'Legacy elevated portable startup was not migrated.' }
    } finally {
        Start-Process -FilePath $PortableExe -ArgumentList '--quit' -Wait
    }
    Invoke-Autostart $PortableExe on
    if ((Get-ScheduledTask -TaskName $taskName -TaskPath '\' -ErrorAction SilentlyContinue) -or
        (Get-RunValue) -ne ('"{0}" --from-run-key' -f $PortableExe)) {
        throw 'Portable autostart did not replace the scheduled task with the Run entry.'
    }
    Invoke-Autostart $PortableExe off
    if (Get-RunValue) { throw 'Uninstall left the portable Run entry behind.' }
    Invoke-Autostart $installed on
    Invoke-Autostart $installed off
    if (Get-ScheduledTask -TaskName $taskName -TaskPath '\' -ErrorAction SilentlyContinue) {
        throw 'Uninstall left the installed task behind.'
    }
} finally {
    Unregister-ScheduledTask -TaskName $taskName -TaskPath '\' -Confirm:$false -ErrorAction SilentlyContinue
    Remove-ItemProperty -LiteralPath $run -Name $taskName -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $folder) {
        Remove-Item -LiteralPath (Join-Path $folder 'ResourceMonitor.exe') -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $folder
    }
}
