[CmdletBinding()]
param(
    [ValidateSet('All', 'Installer', 'Portable')]
    [string]$Format = 'All'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $projectRoot 'build'
$packageDir = Join-Path $buildDir 'packages'
$generator = switch ($Format) {
    'Installer' { 'NSIS' }
    'Portable'  { 'ZIP' }
    'All'       { 'ZIP;NSIS' }
}

& cmake -S $projectRoot -B $buildDir -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { throw "CMake configuration failed ($LASTEXITCODE)." }

& cmake --build $buildDir --config Release --target honormanager-gui
if ($LASTEXITCODE -ne 0) { throw "Build failed ($LASTEXITCODE). Close running Honor Manager processes if files are locked." }

$config = Join-Path $buildDir 'CPackConfig.cmake'
& cpack --config $config -C Release -G $generator -B $packageDir
if ($LASTEXITCODE -ne 0) { throw "Packaging failed ($LASTEXITCODE). The installer generator requires NSIS 3.03 or later." }
