# Compila el frontend y genera release/FlatlineonDeck-vX.Y.Z.zip (para "Install Plugin from ZIP").
# Uso (PowerShell, desde la raiz del repo):   .\scripts\package.ps1
# La capa (bin/libflatline_layer.so) se compila aparte con layer/build.sh.
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

# pnpm escribe avisos en stderr: se comprueba el codigo de salida, no el texto.
pnpm install 2>&1 | Out-Host
if ($LASTEXITCODE -ne 0) { throw "pnpm install fallo" }
pnpm run build 2>&1 | Out-Host
if ($LASTEXITCODE -ne 0) { throw "pnpm run build fallo" }
$ErrorActionPreference = "Stop"

$version = (Get-Content package.json -Raw | ConvertFrom-Json).version
$files = "plugin.json", "package.json", "main.py", "README.md", "LICENSE", "dist/index.js", "bin/libflatline_layer.so", "bin/libflatline_layer32.so"
foreach ($f in $files) { if (-not (Test-Path $f)) { throw "Falta $f" } }

New-Item -ItemType Directory -Force release | Out-Null
$zip = Join-Path $root "release/FlatlineonDeck-v$version.zip"
if (Test-Path $zip) { Remove-Item $zip -Confirm:$false }

# Rutas con "/" (las que espera Decky en Linux), no con "\" como haria Compress-Archive.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$z = [IO.Compression.ZipFile]::Open($zip, "Create")
try {
  foreach ($f in $files) {
    [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, (Join-Path $root $f), "FlatlineonDeck/$f")
  }
} finally { $z.Dispose() }
Write-Host "Listo: $zip"
