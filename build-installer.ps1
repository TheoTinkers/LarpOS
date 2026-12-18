# Builds the release files in dist\:
#   LarpOS-Setup.exe             per-user installer (no admin); also the uninstaller
#   LarpOS-<ver>-portable.zip    unzip anywhere and run bin\LarpOS.exe
#   SHA256SUMS.txt
# Usage: powershell -File build-installer.ps1 [-RegenIcon]
param([switch]$RegenIcon)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$ver = '1.0.0'

$exe = "$root\obj\release\LarpOS.exe"   # separate from bin\ so a running copy doesn't block the build
& "$root\build.ps1" -Out $exe   # also puts the portable toolchain on PATH/INCLUDE/LIB for this session

$ico = "$root\assets\LarpOS.ico"
if ($RegenIcon -or -not (Test-Path $ico)) {
  # Render the squircle emblem at each icon size (small sizes drawn natively, not downscaled) and pack PNGs into one .ico.
  $sizes = 16, 20, 24, 32, 40, 48, 64, 256
  $tmp = Join-Path $env:TEMP "larpos-icon"
  New-Item -ItemType Directory -Force $tmp | Out-Null
  $pngs = foreach ($s in $sizes) {
    $p = "$tmp\icon-$s.png"
    $proc = Start-Process $exe -ArgumentList '--icon', "`"$p`"", $s -Wait -PassThru
    if ($proc.ExitCode -ne 0 -or -not (Test-Path $p)) { throw "icon render failed at $s px" }
    , [IO.File]::ReadAllBytes($p)
  }
  $ms = New-Object IO.MemoryStream
  $w = New-Object IO.BinaryWriter $ms
  $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
  $offset = 6 + 16 * $sizes.Count
  for ($i = 0; $i -lt $sizes.Count; $i++) {
    $d = if ($sizes[$i] -ge 256) { 0 } else { $sizes[$i] }
    $w.Write([byte]$d); $w.Write([byte]$d); $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$offset)
    $offset += $pngs[$i].Length
  }
  foreach ($p in $pngs) { $w.Write($p) }
  [IO.File]::WriteAllBytes($ico, $ms.ToArray())
  Remove-Item -Recurse -Force $tmp
  Write-Host "wrote $ico"
  & "$root\build.ps1" -Out $exe   # relink with the icon
}

$dist = "$root\dist"
New-Item -ItemType Directory -Force $dist, "$root\obj\setup" | Out-Null
Push-Location "$root\installer"
try {
  & rc.exe /nologo "/fo$root\obj\setup\setup.res" setup.rc
  if ($LASTEXITCODE -ne 0) { throw "rc failed ($LASTEXITCODE)" }
} finally { Pop-Location }
& cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /MT /W3 /DUNICODE /D_UNICODE "/Fo$root\obj\setup\\" "/Fe$dist\LarpOS-Setup.exe" `
  "$root\installer\setup.cpp" "$root\obj\setup\setup.res" `
  /link /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib shell32.lib ole32.lib shlwapi.lib advapi32.lib comctl32.lib
if ($LASTEXITCODE -ne 0) { throw "setup build failed ($LASTEXITCODE)" }

$zip = "$dist\LarpOS-$ver-portable.zip"
$stage = "$root\obj\portable\LarpOS"
Remove-Item -Recurse -Force "$root\obj\portable" -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$stage\bin", "$stage\assets\fonts" | Out-Null
Copy-Item $exe "$stage\bin\"
Copy-Item "$root\assets\fonts\*" "$stage\assets\fonts\"
Copy-Item "$root\README.md" "$stage\"
Remove-Item $zip -ErrorAction SilentlyContinue
Compress-Archive -Path $stage -DestinationPath $zip

Get-ChildItem $dist -File | Where-Object Name -ne SHA256SUMS.txt | ForEach-Object {
  "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower(), $_.Name
} | Set-Content "$dist\SHA256SUMS.txt"
Get-ChildItem $dist | Select-Object Name, Length
