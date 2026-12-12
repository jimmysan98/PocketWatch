param()

$ErrorActionPreference = 'Stop'
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$firmwareDirectory = Join-Path $repositoryRoot 'firmware'
$sdkconfigPath = Join-Path $firmwareDirectory 'sdkconfig'

if (-not (Get-Command 'idf.py' -ErrorAction SilentlyContinue)) {
    throw 'ESP-IDF is not active. Open an ESP-IDF PowerShell and run this script again.'
}
if (-not (Get-Command 'python' -ErrorAction SilentlyContinue)) {
    throw 'Python is not available. Activate the ESP-IDF environment and try again.'
}

Push-Location $repositoryRoot
try {
    $targetConfigured = Test-Path -LiteralPath $sdkconfigPath -PathType Leaf
    if ($targetConfigured) {
        $targetConfigured = [bool](Select-String -LiteralPath $sdkconfigPath -Pattern '^CONFIG_IDF_TARGET="esp32s3"$' -Quiet)
    }
    if (-not $targetConfigured) {
        idf.py -C firmware set-target esp32s3
        if ($LASTEXITCODE -ne 0) { throw 'ESP-IDF could not select the ESP32-S3 target.' }
    }

    idf.py -C firmware build
    if ($LASTEXITCODE -ne 0) { throw 'ESP-IDF firmware build failed.' }

    python tools/pack_web.py firmware/build
    if ($LASTEXITCODE -ne 0) { throw 'Web firmware packaging failed.' }
}
finally {
    Pop-Location
}
