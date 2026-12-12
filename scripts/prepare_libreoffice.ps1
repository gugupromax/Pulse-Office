param(
    [string]$BuildDir = 'output/dependencies'
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$cache = Join-Path $repo '.tools/libreoffice-26.8.3'
$msi = Join-Path $cache 'LibreOffice_26.8.3_Win_x86-64.msi'
$extracted = Join-Path $cache 'extracted'
$marker = Join-Path $cache 'extraction.complete'
$build = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $repo $BuildDir }
$target = Join-Path $build 'libreoffice'
$url = 'https://downloadarchive.documentfoundation.org/libreoffice/old/26.8.3.1/win/x86_64/LibreOffice_26.8.3.1_Win_x86-64.msi'
$expected = '0e6918c273eabbdbbd800ee0dacbbf130a14c13c2e4cec861b06dd59e015bf94'
if (Test-Path -LiteralPath $target) { throw "Target already exists; inspect it before replacing: $target" }
New-Item -ItemType Directory -Force -Path $cache | Out-Null
if (-not (Test-Path -LiteralPath $msi -PathType Leaf)) {
    $download = $msi + '-' + [guid]::NewGuid().ToString('N') + '.partial'
    try {
        & curl.exe -fsSL --retry 2 --connect-timeout 20 -o $download $url
        if ($LASTEXITCODE -ne 0) { throw "Download failed with exit code $LASTEXITCODE" }
        if ((Get-FileHash -Algorithm SHA256 -LiteralPath $download).Hash -ne $expected) {
            throw 'LibreOffice MSI SHA-256 does not match the official release.'
        }
        [IO.File]::Move($download, $msi)
    } finally {
        if (Test-Path -LiteralPath $download) { Remove-Item -LiteralPath $download }
    }
}
$actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $msi).Hash.ToLowerInvariant()
if ($actual -ne $expected) { throw "LibreOffice MSI SHA-256 does not match the official release: $actual" }
if (-not (Test-Path -LiteralPath $marker -PathType Leaf)) {
    if (Test-Path -LiteralPath $extracted) { throw "Incomplete extraction exists; inspect it first: $extracted" }
    New-Item -ItemType Directory -Path $extracted | Out-Null
    $arguments = @('/a', ('"' + $msi + '"'), '/qn', ('TARGETDIR="' + $extracted + '"'), '/norestart')
    $proc = Start-Process -FilePath 'msiexec.exe' -ArgumentList $arguments -WindowStyle Hidden -Wait -PassThru
    if ($proc.ExitCode -ne 0) { throw "Administrative extraction failed: $($proc.ExitCode)" }
    [IO.File]::WriteAllText($marker, $expected, [Text.Encoding]::ASCII)
}
if ((Get-Content -LiteralPath $marker -Raw).Trim() -ne $expected) { throw "Extraction marker does not match the verified MSI." }
foreach ($name in @('program/soffice.com', 'program/soffice.exe', 'license.txt', 'NOTICE')) {
    if (-not (Test-Path -LiteralPath (Join-Path $extracted $name) -PathType Leaf)) { throw "Missing runtime file: $name" }
}
New-Item -ItemType Directory -Force -Path $build | Out-Null
$staging = Join-Path $build ('libreoffice-stage-' + [guid]::NewGuid().ToString('N'))
& robocopy.exe $extracted $staging /E /XF 'LibreOffice_26.8.3_Win_x86-64.msi' /NFL /NDL /NJH /NJS /NP
if ($LASTEXITCODE -ge 8) { throw "Runtime copy failed: $LASTEXITCODE" }
# The administrative image puts its x64 redistributables in System64.
foreach ($name in @('concrt140.dll', 'msvcp140.dll', 'msvcp140_1.dll', 'msvcp140_2.dll',
    'msvcp140_atomic_wait.dll', 'msvcp140_codecvt_ids.dll', 'vccorlib140.dll',
    'vcruntime140.dll', 'vcruntime140_1.dll', 'vcruntime140_threads.dll')) {
    Copy-Item -LiteralPath (Join-Path $staging "System64/$name") -Destination (Join-Path $staging 'program')
}
[IO.Directory]::Move($staging, $target)
Write-Output "LibreOffice runtime prepared: $target"
