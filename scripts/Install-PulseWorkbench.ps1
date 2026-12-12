param(
    [string]$Destination = (Join-Path $env:LOCALAPPDATA 'Programs\PulseWorkbench'),
    [switch]$NoShortcut
)
$ErrorActionPreference = 'Stop'
$manifestPath = Join-Path $PSScriptRoot 'manifest.json'
$manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
if ($manifest.edition -ne 'PulseWorkbench' -or $manifest.version -notmatch '^[0-9A-Za-z.-]+$') {
    throw 'Invalid Pulse Workbench manifest.'
}
$id = (Get-FileHash $manifestPath -Algorithm SHA256).Hash.Substring(0,12)
$base = [IO.Path]::GetFullPath($Destination)
$target = Join-Path $base ($manifest.version + '-' + $id)
$files = @($manifest.files)
function Check-Tree([string]$Root) {
    foreach ($item in $files) {
        $relative = [string]$item.path
        if (!$relative.StartsWith('app/', [StringComparison]::Ordinal) -or $relative -match '(^|[/\\])\.\.([/\\]|$)|[:\\]') { throw "Invalid path: $relative" }
        $path = [IO.Path]::GetFullPath((Join-Path $Root $relative))
        if (-not $path.StartsWith(([IO.Path]::GetFullPath($Root) + '\'), [StringComparison]::OrdinalIgnoreCase)) { throw "Invalid path: $relative" }
        if (-not [IO.File]::Exists($path) -or (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $item.sha256) {
            throw "File verification failed: $relative"
        }
    }
}
Check-Tree $PSScriptRoot
[void][IO.Directory]::CreateDirectory($base)
if ([IO.Directory]::Exists($target)) {
    Check-Tree $target
} else {
    $stage = Join-Path $base ('.install-' + [guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($stage)
    foreach ($item in $files) {
        $dest = Join-Path $stage $item.path
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest))
        [IO.File]::Copy((Join-Path $PSScriptRoot $item.path), $dest, $false)
    }
    Check-Tree $stage
    [IO.Directory]::Move($stage,$target)
}
$exe = Join-Path $target 'app\pulse.exe'
if (!$NoShortcut) {
    $programs = [Environment]::GetFolderPath('Programs')
    $shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path $programs 'Pulse Workbench.lnk'))
    $shortcut.TargetPath = $exe
    $shortcut.WorkingDirectory = [IO.Path]::GetDirectoryName($exe)
    $shortcut.Save()
}
Write-Output $exe
