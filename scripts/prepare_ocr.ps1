param(
    [string]$BuildDir = 'output/dependencies',
    [string]$Python = 'python'
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$build = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $repo $BuildDir }
$target = Join-Path $build 'ocr-worker'
$source = Join-Path $repo 'office/ocr'
if (Test-Path -LiteralPath $target) { throw "OCR runtime already exists: $target" }
& $Python -c 'import struct,sys; sys.exit(sys.version_info[:2] != (3,12) or struct.calcsize(chr(80)) != 8)'
if ($LASTEXITCODE -ne 0) { throw 'OCR worker preparation requires 64-bit Python 3.12.' }

$venv = Join-Path $build 'ocr-venv'
$runtime = Join-Path $venv 'Scripts/python.exe'
& $Python -m venv $venv
if ($LASTEXITCODE -ne 0) { throw 'OCR virtual environment creation failed.' }
& $runtime -m pip install --disable-pip-version-check -r (Join-Path $source 'requirements.txt')
if ($LASTEXITCODE -ne 0) { throw 'OCR dependency preparation failed.' }
$staging = Join-Path $build ('ocr-stage-' + [guid]::NewGuid().ToString('N'))
& $runtime -m PyInstaller --noconfirm --clean --distpath $staging `
    --workpath (Join-Path $build 'ocr-build') (Join-Path $source 'worker.spec')
if ($LASTEXITCODE -ne 0) { throw 'OCR worker build failed.' }
$worker = Join-Path $staging 'ocr-worker'
& $Python (Join-Path $repo 'tools/pack_installer/check_workbench_runtime.py') --ocr-dir $worker
if ($LASTEXITCODE -ne 0) { throw 'OCR worker verification failed.' }
[IO.Directory]::Move($worker, $target)
Remove-Item -LiteralPath $staging
Write-Output "OCR runtime prepared: $target"
