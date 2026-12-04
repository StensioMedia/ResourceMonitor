$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $version = (Get-Content VERSION -Raw).Trim()
    $prefix = "ResourceMonitor-$version"
    $setup = "$prefix-setup.exe"
    $portable = "$prefix-portable.zip"
    foreach ($binary in @('ResourceMonitor.exe', $setup)) {
        if ((Get-Item "dist/$binary").VersionInfo.ProductVersion -ne $version) {
            throw "$binary has the wrong version"
        }
    }

    $stage = New-Item -ItemType Directory -Path ("build/portable-" + [guid]::NewGuid())
    try {
        Copy-Item dist/ResourceMonitor.exe, third_party/pawnio/IntelMSR.bin, third_party/pawnio/AMDFamily17.bin, THIRD_PARTY_NOTICES.md $stage
        Copy-Item LICENSE "$stage/LICENSE.txt"
        Copy-Item src/fonts/OFL.txt "$stage/OFL-Barlow.txt"
        Copy-Item third_party/pawnio/COPYING "$stage/COPYING-PawnIO-modules.txt"
        New-Item -ItemType Directory -Force release | Out-Null
        Compress-Archive "$stage/*" "release/$portable" -Force
        Copy-Item "dist/$setup" "release/$setup"
        $sums = foreach ($name in @($setup, $portable)) {
            $digest = (Get-FileHash "release/$name" -Algorithm SHA256).Hash.ToLowerInvariant()
            "$digest  $name"
        }
        [IO.File]::WriteAllText("$PSScriptRoot/release/SHA256SUMS.txt", ($sums -join "`n") + "`n", [Text.Encoding]::ASCII)
    } finally {
        Get-ChildItem -LiteralPath $stage.FullName -File | Remove-Item
        Remove-Item -LiteralPath $stage.FullName
    }
} finally {
    Pop-Location
}
