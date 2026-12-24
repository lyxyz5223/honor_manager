#Requires -RunAsAdministrator

param([string]$Executable)

$ErrorActionPreference = 'Stop'
$workspace = Split-Path -Parent $PSScriptRoot
if (-not $Executable) {
    foreach ($candidate in @('build-gui\honormanager.exe', 'build\honormanager.exe')) {
        $path = Join-Path $workspace $candidate
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            $Executable = $path
            break
        }
    }
}
if (-not $Executable) { throw 'No built honormanager.exe found. Supply -Executable.' }
$Executable = (Resolve-Path -LiteralPath $Executable).Path

function Read-Mode {
    $result = & $Executable --direct performance get
    if ($LASTEXITCODE -ne 0) { throw "Firmware read failed (exit $LASTEXITCODE)." }
    return ($result -join '').Trim()
}

$initial = Read-Mode
$session = "HonorHunterObservation-$PID"
$directory = Join-Path ([System.IO.Path]::GetTempPath()) (
    'HonorHunterObservation-{0}-{1}' -f (Get-Date -Format 'yyyyMMdd-HHmmss'), $PID
)
New-Item -ItemType Directory -Path $directory | Out-Null
$trace = Join-Path $directory 'wmi.etl'
$markers = Join-Path $directory 'markers.csv'

function Record-Marker($step, $stage, $mode = '') {
    [pscustomobject]@{
        time = [DateTimeOffset]::Now.ToString('o')
        step = $step
        stage = $stage
        firmwareMode = $mode
    } | Export-Csv -LiteralPath $markers -NoTypeInformation -Encoding utf8 -Append
}

Write-Host "Initial firmware mode: $initial"
Write-Host "Open HONOR PC Manager > Performance Management and connect AC power."
Write-Host "The script only reads the mode and records WMI activity."
Write-Host "Capture folder: $directory"
[void](Read-Host 'Press Enter when ready to start')
& logman.exe create trace $session -ets -p 'Microsoft-Windows-WMI-Activity' '0x8000000000000000' '0x4' -o $trace
if ($LASTEXITCODE -ne 0) { throw 'The WMI trace session could not be started.' }

try {
    Record-Marker 'initial' 'read' $initial
    $steps = @(
        @{ name = 'smart'; text = 'Select Smart mode' }
        @{ name = 'performance'; text = 'Select High Performance mode' }
        @{ name = 'hunter'; text = 'Select HUNTER mode' }
        @{ name = 'restore'; text = "Restore the initial mode ($initial)" }
    )
    foreach ($step in $steps) {
        Record-Marker $step.name 'before'
        [void](Read-Host "$($step.text) in HONOR PC Manager, then press Enter")
        Record-Marker $step.name 'after'
        try {
            $actual = Read-Mode
            Record-Marker $step.name 'read' $actual
            Write-Host "Observed firmware mode: $actual"
        } catch {
            Record-Marker $step.name 'read_error'
            Write-Warning $_.Exception.Message
        }
    }
} finally {
    & logman.exe stop $session -ets
    if ($LASTEXITCODE -ne 0) { Write-Warning "Could not stop the trace session $session." }
    Write-Host "Capture folder: $directory"
}
