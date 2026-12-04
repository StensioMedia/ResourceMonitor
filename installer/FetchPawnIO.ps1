param(
    [Parameter(Mandatory)][uri]$Uri,
    [Parameter(Mandatory)][string]$OutputFile,
    [Parameter(Mandatory)][string]$ExpectedHash
)

$ErrorActionPreference = 'Stop'
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -UseBasicParsing -Uri $Uri -OutFile $OutputFile
} catch {
    Write-Output "PawnIO download failed: $_"
    exit 1
}

try {
    if ((Get-FileHash -LiteralPath $OutputFile -Algorithm SHA256).Hash -ne $ExpectedHash) {
        throw 'SHA-256 mismatch.'
    }
    $signature = Get-AuthenticodeSignature -LiteralPath $OutputFile
    if ($signature.Status -ne 'Valid') { throw "Authenticode status: $($signature.Status)." }
    $publisher = $signature.SignerCertificate
    if ($publisher.GetNameInfo('SimpleName', $false) -ne 'namazso.eu' -or
        $publisher.Subject -notmatch '(?:^|,\s*)O=namazso(?:,|$)') {
        throw "Unexpected publisher: $($publisher.Subject)."
    }
} catch {
    Write-Output "PawnIO verification failed: $_"
    exit 2
}

exit 0
