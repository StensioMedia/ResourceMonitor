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
    foreach ($attempt in 1..2) {
        Invoke-Autostart $installed on
        $task = Get-ScheduledTask -TaskName $taskName -TaskPath '\'
        if ($task.Principal.RunLevel -ne 'Highest' -or
            $task.Actions.Execute.Trim('"') -ine $installed -or
            $task.Principal.LogonType -ne 'Interactive' -or (Get-RunValue)) {
            throw 'Unexpected installed autostart configuration.'
        }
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
