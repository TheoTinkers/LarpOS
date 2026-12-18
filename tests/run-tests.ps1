# Builds and runs the LarpOS tests with the same toolchain as build.ps1.
#   powershell -File tests\run-tests.ps1          # unit tests only (offscreen, safe anywhere)
#   powershell -File tests\run-tests.ps1 -Live    # also starts bin\LarpOS.exe twice and drives it (~30 s, briefly hides the taskbar)
#   powershell -File tests\run-tests.ps1 -Usability  # also runs tests\usability.cpp (~15 s, briefly hides the taskbar)
param([switch]$Live, [switch]$Usability)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$tc = Join-Path $root 'toolchain'
if (Test-Path "$tc\VC\Tools\MSVC") {
  $msvc = (Get-ChildItem "$tc\VC\Tools\MSVC" -Directory | Sort-Object Name | Select-Object -Last 1).FullName
  $kits = "$tc\sdk\Windows Kits\10"
  $sdkv = (Get-ChildItem "$kits\Include" -Directory | Sort-Object Name | Select-Object -Last 1).Name
  $env:PATH = "$msvc\bin\Hostx64\x64;$kits\bin\$sdkv\x64;$env:PATH"
  $env:INCLUDE = "$msvc\include;$kits\Include\$sdkv\ucrt;$kits\Include\$sdkv\shared;$kits\Include\$sdkv\um;$kits\Include\$sdkv\winrt;$kits\Include\$sdkv\cppwinrt"
  $env:LIB = "$msvc\lib\x64;$kits\Lib\$sdkv\ucrt\x64;$kits\Lib\$sdkv\um\x64"
}
$out = "$root\obj\tests"
New-Item -ItemType Directory -Force $out | Out-Null
$libs = 'd2d1.lib dwrite.lib windowscodecs.lib user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib version.lib powrprof.lib uuid.lib comctl32.lib dwmapi.lib dxguid.lib CoreMessaging.lib WindowsApp.lib' -split ' '
$flags = '/nologo', '/std:c++20', '/utf-8', '/EHsc', '/O2', '/MT', '/W3', '/DUNICODE', '/D_UNICODE', "/Fo$out\\"

# unit.cpp #includes shell.cpp and finder.cpp; main.cpp is replaced by the test's own entry point.
$src = Get-ChildItem "$root\src\*.cpp" | Where-Object { $_.Name -notin 'main.cpp', 'shell.cpp', 'finder.cpp' } | ForEach-Object FullName
$log = & cl.exe @flags "/Fe$out\unit.exe" "$PSScriptRoot\unit.cpp" $src /link /SUBSYSTEM:CONSOLE @libs
if ($LASTEXITCODE -ne 0) { $log | Select-String 'error' | Select-Object -First 15 | Out-Host; throw "unit test build failed" }
Write-Host "== unit tests =="
& "$out\unit.exe"
$failed = $LASTEXITCODE

if ($Live) {
  & cl.exe @flags "/Fe$out\live.exe" "$PSScriptRoot\live.cpp" /link /SUBSYSTEM:CONSOLE user32.lib ole32.lib | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "live test build failed" }
  Write-Host "`n== live tests =="
  & "$out\live.exe" "$root\bin\LarpOS.exe"
  $failed += $LASTEXITCODE
}

if ($Usability) {
  & cl.exe @flags /DNOMINMAX "/Fe$out\usability.exe" "$PSScriptRoot\usability.cpp" /link /SUBSYSTEM:CONSOLE user32.lib shell32.lib dwmapi.lib | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "usability test build failed" }
  Write-Host "`n== usability checks =="
  & "$out\usability.exe" "$root\bin\LarpOS.exe"
  $failed += $LASTEXITCODE
}
exit $failed
