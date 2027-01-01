param([Parameter(Mandatory = $true)][string]$Exe)

$ErrorActionPreference = 'Stop'

function Invoke-Honor([string[]]$CommandArgs) {
    $output = & $Exe @CommandArgs 2>&1 | Out-String
    return [pscustomobject]@{ Code = $LASTEXITCODE; Output = $output.Trim() }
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
Write-Output 'ipc smoke passed'
