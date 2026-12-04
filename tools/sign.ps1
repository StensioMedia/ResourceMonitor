param([Parameter(Mandatory)][string]$File)
$ErrorActionPreference = 'Stop'
$tool = Get-ChildItem "${env:ProgramFiles(x86)}/Windows Kits/10/bin/10.*/x64/signtool.exe" |
    Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1
$client = "$env:USERPROFILE/artifact-signing/client/bin/x64/Azure.CodeSigning.Dlib.dll"
& $tool.FullName sign /fd SHA256 /td SHA256 /tr http://timestamp.acs.microsoft.com /dlib $client /dmdf "$PSScriptRoot/artifact-signing.json" $File
if ($LASTEXITCODE) { throw "Signing failed for $File" }
& $tool.FullName verify /pa /tw $File
if ($LASTEXITCODE) { throw "Signature verification failed for $File" }
