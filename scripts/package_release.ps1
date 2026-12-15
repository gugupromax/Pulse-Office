#requires -Version 7.2
param(
    [Parameter(Mandatory = $true)]
    [string]$CodeSigningThumbprint,
    [Parameter(Mandatory = $true)]
    [uri]$TimestampUrl
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
$revision = (Get-Content -LiteralPath (Join-Path $repo "cmake/workbench-revision.txt") -Raw).Trim()
$version = (Get-Content -LiteralPath (Join-Path $repo "version.txt") -TotalCount 1).Trim()
$buildPath = [System.IO.Path]::GetFullPath((Join-Path $repo "build"))
if ($TimestampUrl.Scheme -ne "https") {
    throw "TimestampUrl must use HTTPS"
}
if ($CodeSigningThumbprint -notmatch '^[0-9A-Fa-f]{40}$') {
    throw "CodeSigningThumbprint must be a SHA-1 certificate thumbprint"
}

& (Join-Path $repo "build_release.bat") /symbols
if ($LASTEXITCODE -ne 0) { throw "Release build failed" }

$signTool = (Get-Command signtool.exe -ErrorAction Stop).Source
. "$PSScriptRoot/release_payload.ps1"
function Invoke-Sign([string[]]$names) {
    foreach ($name in $names) {
        $path = Join-Path $buildPath $name
        if (-not (Test-Path -LiteralPath $path)) { throw "Missing release binary: $path" }
        & $signTool sign /sha1 $CodeSigningThumbprint /fd SHA256 /tr $TimestampUrl.AbsoluteUri /td SHA256 $path
        if ($LASTEXITCODE -ne 0) { throw "Code signing failed: $path" }
    }
}
# The enhancement packs (content search, AI) go first: pulse.exe compiles in the
# SHA-256 of the signed pack files, so the catalogs and LZMS assets are
# regenerated from them and pulse.exe is rebuilt before it is signed itself.
Invoke-Sign $PulsePackExecutables
& cmd /c "call `"$repo\scripts\vcvars.bat`" >nul && cmake --build `"$buildPath`" --target pulse"
if ($LASTEXITCODE -ne 0) { throw "Rebuilding pulse.exe for the signed enhancement packs failed" }
$contentPack = Join-Path $buildPath "content-pack"
& "$PSScriptRoot/check_content_pack.ps1" -PackDir $contentPack -BuildDir $buildPath
$aiPack = Join-Path $buildPath "ai-pack"
& "$PSScriptRoot/check_content_pack.ps1" -Key ai -PackDir $aiPack -BuildDir $buildPath
Invoke-Sign ($PulseWorkbenchExecutables | Where-Object { $_ -notin $PulsePackExecutables })
$contentDist = Join-Path $repo "dist\content-pack-windows"
New-Item -ItemType Directory -Path $contentDist -Force | Out-Null
Copy-Item -Path (Join-Path $contentPack "*") -Destination $contentDist -Force
$aiDist = Join-Path $repo "dist\ai-pack-windows"
New-Item -ItemType Directory -Path $aiDist -Force | Out-Null
Copy-Item -Path (Join-Path $aiPack "*") -Destination $aiDist -Force

& "$PSScriptRoot/pack_setup.bat" $buildPath windows
if ($LASTEXITCODE -ne 0) { throw "Workbench packaging failed" }
$archive = Join-Path $repo "dist\PulseWorkbench-$version-workbench.$revision-windows-x64.zip"

& "$PSScriptRoot/archive_symbols.ps1" -BuildDir 'build' -Workbench

$buildId = (Get-Content -LiteralPath (Join-Path $buildPath "pulse_build_id.txt") -TotalCount 1).Trim()
$hashArtifacts = @($archive, (Join-Path $repo "dist\PulseSetup-$version-r$revision-x64.exe"))
foreach ($name in $PulseWorkbenchExecutables) { $hashArtifacts += Join-Path $buildPath $name }
$hashArtifacts += @(Get-ChildItem -LiteralPath $contentDist, $aiDist -Filter "*.lzms" | ForEach-Object { $_.FullName })
$hashes = foreach ($path in $hashArtifacts) {
    $item = Get-Item -LiteralPath $path
    [ordered]@{
        file = $item.Name
        bytes = $item.Length
        sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}
$hashManifest = [ordered]@{
    schema = 1
    version = $version
    build_id = $buildId
    artifacts = @($hashes)
} | ConvertTo-Json -Depth 4
[System.IO.File]::WriteAllText(
    (Join-Path $repo "dist\hashes.json"), $hashManifest + "`n",
    [System.Text.UTF8Encoding]::new($false))

Write-Host "Release package complete: $archive"
