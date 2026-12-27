#Requires -RunAsAdministrator

[CmdletBinding()]
param(
    [ValidateRange(1, 30)]
    [int]$Samples = 8,
    [ValidateRange(1, 10)]
    [int]$IntervalSeconds = 2
)

$ErrorActionPreference = 'Stop'
$workspace = Split-Path -Parent $PSScriptRoot
$cli = Join-Path $workspace 'build\honormanager.exe'
if (-not (Test-Path -LiteralPath $cli -PathType Leaf)) { throw 'Build honormanager.exe in build first.' }

function Read-FanCommand {
    param([string[]]$Command)
    $output = & $cli --direct @Command 2>&1
    if ($LASTEXITCODE -ne 0) { throw "Read failed (exit $LASTEXITCODE): $($output -join ' ')" }
    return $output -join ' '
}

if ((Read-FanCommand @('performance', 'get')) -ne 'hunter') {
    throw 'Enter HUNTER manually before starting the capture.'
}
$initial = Read-FanCommand @('performance', 'fan', 'get')
$folder = Join-Path $workspace ('build-observations\FanRpm-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $folder | Out-Null
$csv = Join-Path $folder 'fan-rpm.csv'

function Record-Samples {
    param([string]$Stage)
    for ($i = 0; $i -lt $Samples; $i++) {
        $row = [pscustomobject]@{
            time = [DateTimeOffset]::Now.ToString('o')
            stage = $Stage
            decoded = Read-FanCommand @('performance', 'fan', 'get')
            fan1 = Read-FanCommand @('sensors', 'fan', '1', '--raw')
            fan2 = Read-FanCommand @('sensors', 'fan', '2', '--raw')
        }
        $row | Export-Csv -LiteralPath $csv -NoTypeInformation -Encoding utf8 -Append
        Write-Host "$Stage $($i + 1)/$Samples $($row.decoded)"
        if ($i + 1 -lt $Samples) { Start-Sleep -Seconds $IntervalSeconds }
    }
}

Write-Host "Initial reading: $initial"
Write-Host "Capture folder: $folder"
Write-Host 'Keep the same adapter and workload throughout. The script only reads firmware.'
Record-Samples 'initial'
try {
    $answer = Read-Host 'Change to one other available fan level using the app being tested, then press Enter. Type skip to finish'
    if ($answer -ne 'skip') { Record-Samples 'changed' }
} finally {
    Write-Host "If you changed the preset, restore its original value manually. Initial reading: $initial"
    Write-Host "Capture folder: $folder"
}
