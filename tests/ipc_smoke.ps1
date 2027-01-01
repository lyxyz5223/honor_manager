param([Parameter(Mandatory = $true)][string]$Exe)

$ErrorActionPreference = 'Stop'

function Invoke-Honor([string[]]$CommandArgs) {
    $output = & $Exe @CommandArgs 2>&1 | Out-String
    return [pscustomobject]@{ Code = $LASTEXITCODE; Output = $output.Trim() }
}

$isAdmin = [Security.Principal.WindowsPrincipal]::new(
    [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

function Get-GuiDisplayField([string]$Name) {
    $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $session = [System.Diagnostics.Process]::GetCurrentProcess().SessionId
    $pipeName = "honormanager-v1-$sid-$session"
    $pipe = [System.IO.Pipes.NamedPipeClientStream]::new(
        '.', $pipeName, [System.IO.Pipes.PipeDirection]::InOut,
        [System.IO.Pipes.PipeOptions]::None)
    try {
        $pipe.Connect(3000)
        $pipe.ReadMode = [System.IO.Pipes.PipeTransmissionMode]::Message
        $request = [Text.Encoding]::UTF8.GetBytes(((@('HM1', 'gui', 'display', '0') -join [char]0) + [char]0))
        $pipe.Write($request, 0, $request.Length)
        $pipe.Flush()
        $buffer = [byte[]]::new(16384)
        $read = $pipe.Read($buffer, 0, $buffer.Length)
        if ($read -le 0) { throw 'Empty reply from server' }
        $reply = [Text.Encoding]::UTF8.GetString($buffer, 0, $read)
        $ack = [Text.Encoding]::UTF8.GetBytes('ack')
        $pipe.Write($ack, 0, $ack.Length)
        $pipe.Flush()
    } finally {
        $pipe.Dispose()
    }
    $fields = $reply.Split([char]0)
    if ($fields.Length -lt 4 -or $fields[0] -ne 'HM1' -or $fields[1] -ne '0') {
        throw "Invalid display snapshot reply: $reply"
    }
    for ($index = 4; $index + 1 -lt $fields.Length; $index += 2) {
        if ($fields[$index] -eq $Name) { return $fields[$index + 1] }
    }
    throw "Field '$Name' missing from display snapshot: $reply"
}

function Assert-DisplayAwake([bool]$Expected) {
    $value = Get-GuiDisplayField 'awake'
    if ($value -notin @('on', 'off')) { throw "Invalid awake value: $value" }
    $actual = $value -eq 'on'
    if ($actual -ne $Expected) {
        throw "Expected awake=$($Expected ? 'on' : 'off'), got $value"
    }
}

function Wait-HonorPowerRequest([bool]$Expected, [int]$TimeoutMilliseconds = 2000) {
    if (-not $isAdmin) { return }
    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMilliseconds)
    while ($true) {
        $output = & powercfg /requests 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) { throw "powercfg /requests failed: $output" }
        $present = $output -match 'honormanager\.exe'
        if ($present -eq $Expected) { return }
        if ([DateTime]::UtcNow -ge $deadline) {
            throw "Expected honor power request present=$Expected, powercfg output:`n$output"
        }
        Start-Sleep -Milliseconds 100
    }
}

$existing = Invoke-Honor @('server', 'status')
if ($existing.Code -eq 0 -and $existing.Output -match 'server=running') {
    # A user-started server owns the pipe; verify read-only access and leave it alone.
    Write-Output "existing server OK"
    exit 0
}

$started = Invoke-Honor @('server', 'start')
if ($started.Code -ne 0 -or $started.Output -notmatch 'server=running') {
    throw "server start failed (exit $($started.Code)): $($started.Output)"
}
try {
    $status = Invoke-Honor @('server', 'status')
    if ($status.Code -ne 0 -or $status.Output -notmatch 'server=running pid=\d+') {
        throw "server status failed: $($status.Output)"
    }
    $invalid = Invoke-Honor @('server', 'unknown-command')
    if ($invalid.Code -eq 0) {
        throw 'Unknown server command unexpectedly succeeded'
    }
    $jobs = 1..4 | ForEach-Object {
        Start-Job -ScriptBlock {
            param($path)
            $out = & $path server status 2>&1 | Out-String
            [pscustomobject]@{ Code = $LASTEXITCODE; Output = $out.Trim() }
        } -ArgumentList $Exe
    }
    foreach ($job in $jobs) {
        $result = Receive-Job -Job $job -Wait -AutoRemoveJob
        if ($result.Code -ne 0 -or $result.Output -notmatch 'server=running') {
            throw "Concurrent server status failed: $($result.Output)"
        }
    }

    $on = Invoke-Honor @('display', 'awake', 'on')
    if ($on.Code -ne 0 -or $on.Output -ne 'on') {
        throw "display awake on failed (exit $($on.Code)): $($on.Output)"
    }
    Assert-DisplayAwake $true
    Wait-HonorPowerRequest $true
    if (-not $isAdmin) { Write-Output 'not elevated: powercfg request check skipped' }

    $off = Invoke-Honor @('display', 'awake', 'off')
    if ($off.Code -ne 0 -or $off.Output -ne 'off') {
        throw "display awake off failed (exit $($off.Code)): $($off.Output)"
    }
    Assert-DisplayAwake $false
    Wait-HonorPowerRequest $false

    $rearm = Invoke-Honor @('display', 'awake', 'on')
    if ($rearm.Code -ne 0 -or $rearm.Output -ne 'on') {
        throw "display awake on (before stop) failed (exit $($rearm.Code)): $($rearm.Output)"
    }
    Assert-DisplayAwake $true
    Wait-HonorPowerRequest $true
} finally {
    $stopped = Invoke-Honor @('server', 'stop')
    if ($stopped.Code -ne 0) {
        Write-Error "server stop failed (exit $($stopped.Code)): $($stopped.Output)"
    }
}
$after = Invoke-Honor @('server', 'status')
if ($after.Code -eq 0) {
    throw 'Server is still running after stop'
}
Wait-HonorPowerRequest $false
Write-Output 'ipc smoke passed'
