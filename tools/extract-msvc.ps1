# Unpacks the packages fetched by fetch-msvc.js into toolchain\ (no admin needed).
$ErrorActionPreference = 'Stop'
$root = Join-Path $PSScriptRoot '..\toolchain' | Resolve-Path
$dl = Join-Path $root '_dl'
$list = Get-Content (Join-Path $dl 'list.json') -Raw | ConvertFrom-Json
Add-Type -AssemblyName System.IO.Compression.FileSystem
foreach ($v in $list.vsix) {
  $zip = [IO.Compression.ZipFile]::OpenRead($v)
  foreach ($e in $zip.Entries) {
    if (-not $e.FullName.StartsWith('Contents/') -or $e.FullName.EndsWith('/')) { continue }
    $rel = [Uri]::UnescapeDataString($e.FullName.Substring(9)).Replace('/', '\')
    $out = Join-Path $root $rel
    New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
    [IO.Compression.ZipFileExtensions]::ExtractToFile($e, $out, $true)
  }
  $zip.Dispose()
}
$sdkTmp = Join-Path $root 'sdk'
foreach ($m in $list.msi) {
  $p = Start-Process msiexec.exe -ArgumentList "/a `"$m`" /qn TARGETDIR=`"$sdkTmp`"" -Wait -PassThru
  if ($p.ExitCode -ne 0) { Write-Host "msi failed $($p.ExitCode): $m" }
}
Get-ChildItem $sdkTmp -Filter *.msi -File | Remove-Item
Write-Host 'extracted'
