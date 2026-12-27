# SPDX-License-Identifier: GPL-3.0-or-later
# Assemble the ROM-free ReplicantDragoon Windows x64 release archive.
$ErrorActionPreference = "Stop"

$Root = (Resolve-Path "$PSScriptRoot\..\..").Path
$PkgName = "ReplicantDragoon-Windows-x64"
$BuildDir = Join-Path $Root "build\windows-x64"
$OutDir = Join-Path $Root "dist\$PkgName"

Write-Host "=== ReplicantDragoon Windows x64 Release Builder ==="

cmake -S (Join-Path $Root "recomp-runtime") -B $BuildDir -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DRECOMP_PDO_USA=ON

cmake --build $BuildDir --parallel `
  --target recomp_runtime_test dragoon_vk_probe recomp_freedreno_vulkan_test

if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "bin") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "tools\pdo-usa") | Out-Null

foreach ($bin in @("dragoon_vk_probe.exe", "recomp_runtime_test.exe", "recomp_freedreno_vulkan_test.exe", "SDL3.dll", "shaderc.dll")) {
    $src = Join-Path $BuildDir $bin
    if (Test-Path $src) { Copy-Item $src (Join-Path $OutDir "bin\") }
}

foreach ($f in @("build_game.bat", "run_game.bat", "LICENSE", "NOTICE", "README.md")) {
    Copy-Item (Join-Path $Root $f) $OutDir
}
foreach ($t in @("build_game.py", "extract_iso.py", "run_game.py", "xbe_info.py")) {
    Copy-Item (Join-Path $Root "tools\$t") (Join-Path $OutDir "tools\")
}
Copy-Item (Join-Path $Root "tools\pdo-usa\*") (Join-Path $OutDir "tools\pdo-usa\")

# Bundle ROM-free BYOD build sources so end-users can run build_game.bat <disc.iso> standalone
Copy-Item -Recurse (Join-Path $Root "recomp-runtime") (Join-Path $OutDir "recomp-runtime")
Copy-Item -Recurse (Join-Path $Root "xbe") (Join-Path $OutDir "xbe")
New-Item -ItemType Directory -Force -Path (Join-Path $OutDir "platform") | Out-Null
Copy-Item -Recurse (Join-Path $Root "platform\linux") (Join-Path $OutDir "platform\linux")
$LifterSrc = Join-Path $Root "tools\xboxrecomp"
if (Test-Path $LifterSrc) {
    Copy-Item -Recurse $LifterSrc (Join-Path $OutDir "tools\xboxrecomp")
    $LifterGit = Join-Path $OutDir "tools\xboxrecomp\.git"
    if (Test-Path $LifterGit) { Remove-Item -Recurse -Force $LifterGit }
}
Get-ChildItem -Path $OutDir -Directory -Recurse -Filter "__pycache__" | Remove-Item -Recurse -Force

$ZipPath = Join-Path $Root "dist\$PkgName.zip"
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
Compress-Archive -Path $OutDir -DestinationPath $ZipPath

$Hash = (Get-FileHash -Algorithm SHA256 $ZipPath).Hash.ToLowerInvariant()
"$Hash  $PkgName.zip" | Out-File -Encoding ascii -NoNewline "$ZipPath.sha256"

Write-Host "=== Release archive ready: $ZipPath ==="
