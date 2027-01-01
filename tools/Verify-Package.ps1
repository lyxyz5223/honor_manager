[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$PackageDir,
    [Parameter(Mandatory = $true)][string]$Version
)

$ErrorActionPreference = 'Stop'
$packageDir = (Resolve-Path -LiteralPath $PackageDir).Path
$installer = Join-Path $packageDir "HonorManager-$Version-win64.exe"
$portable = Join-Path $packageDir "HonorManager-$Version-win64.zip"

function Get-PackageRoot([string]$Directory) {
    if (Test-Path -LiteralPath (Join-Path $Directory 'honormanager.exe') -PathType Leaf) {
        return $Directory
    }
    $children = @(Get-ChildItem -LiteralPath $Directory -Directory)
    if ($children.Count -eq 1) {
        $nested = Join-Path $children[0].FullName 'honormanager.exe'
        if (Test-Path -LiteralPath $nested -PathType Leaf) {
            return $children[0].FullName
        }
    }
    throw "Package root with honormanager.exe not found in: $Directory"
}

function Assert-PackageFiles([string]$Directory) {
    $root = Get-PackageRoot $Directory
    foreach ($name in @('honormanager.exe', 'honormanager-gui.exe', 'LICENSE')) {
        $path = Join-Path $root $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Missing packaged file: $path"
        }
    }
    $licenses = Join-Path $root 'licenses'
    if (-not (Test-Path -LiteralPath $licenses -PathType Container)) {
        throw "Missing packaged licenses directory: $licenses"
    }
    $output = & (Join-Path $root 'honormanager.exe') --version 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) {
        throw "Packaged honormanager.exe --version failed (exit $LASTEXITCODE): $output"
    }
    if ($output.Trim() -ne $Version) {
        throw "Packaged honormanager.exe reports '$($output.Trim())', expected '$Version'"
    }
}

foreach ($file in @($installer, $portable)) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing package: $file"
    }
    if ((Get-Item -LiteralPath $file).Length -le 0) {
        throw "Empty package: $file"
    }
}

$verifyRoot = Join-Path ([IO.Path]::GetTempPath()) ('honor-verify-' + [guid]::NewGuid().ToString('N'))
try {
    New-Item -ItemType Directory -Path $verifyRoot | Out-Null

    $portableDir = Join-Path $verifyRoot 'portable'
    Expand-Archive -LiteralPath $portable -DestinationPath $portableDir
    Assert-PackageFiles $portableDir

    $installedDir = Join-Path $verifyRoot 'installed'
    $install = Start-Process -FilePath $installer -ArgumentList '/S', "/D=$installedDir" -Wait -PassThru
    if ($install.ExitCode -ne 0) {
        throw "Installer failed (exit $($install.ExitCode))"
    }
    Assert-PackageFiles $installedDir
    $installedCli = Join-Path (Get-PackageRoot $installedDir) 'honormanager.exe'
    $uninstaller = Get-ChildItem -LiteralPath $installedDir -Recurse -File |
        Where-Object { $_.Name -match '^[Uu]ninstall.*\.exe$' } |
        Select-Object -First 1
    if (-not $uninstaller) {
        throw "Uninstaller missing in installed package: $installedDir"
    }
    $uninstallArgs = @('/S')
    $uninstall = Start-Process -FilePath $uninstaller.FullName -ArgumentList $uninstallArgs -Wait -PassThru
    if ($uninstall.ExitCode -ne 0) {
        throw "Uninstaller failed (exit $($uninstall.ExitCode))"
    }
    $deadline = [DateTime]::UtcNow.AddSeconds(15)
    while ((Test-Path -LiteralPath $installedCli) -and [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 200
    }
    if (Test-Path -LiteralPath $installedCli) {
        throw "Uninstaller did not remove installed binaries from: $installedDir"
    }
} finally {
    if (Test-Path -LiteralPath $verifyRoot) {
        Remove-Item -LiteralPath $verifyRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$installerHash = (Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash
$portableHash = (Get-FileHash -LiteralPath $portable -Algorithm SHA256).Hash
Write-Output "installer=$installer sha256=$installerHash"
Write-Output "portable=$portable sha256=$portableHash"
