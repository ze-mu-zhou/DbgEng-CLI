param(
    [Parameter(Mandatory = $true)]
    [string]$HostPath,

    [Parameter(Mandatory = $true)]
    [string]$TargetPath,

    [Parameter(Mandatory = $true)]
    [string]$RuntimeDirectory,

    [Parameter(Mandatory = $true)]
    [ValidateSet(
        'launch-exit',
        'interrupt-terminate',
        'attach-detach',
        'isolation',
        'cleanup-isolation',
        'probe-isolation',
        'host-protection',
        'event-fairness',
        'input-validation',
        'breakpoints',
        'registers',
        'step-basic',
        'step-out',
        'debug-feature-isolation'
    )]
    [string]$Scenario
)

$ErrorActionPreference = 'Stop'
$env:DBGENG_CLI_RUNTIME_DIR = $RuntimeDirectory

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) {
        throw $Message
    }
}

function Start-Kernel {
    $start = [System.Diagnostics.ProcessStartInfo]::new($HostPath)
    $start.UseShellExecute = $false
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $start.CreateNoWindow = $true
    return [System.Diagnostics.Process]::Start($start)
}

function Send-Request {
    param([System.Diagnostics.Process]$Kernel, [hashtable]$Request)
    $Kernel.StandardInput.WriteLine(($Request | ConvertTo-Json -Compress))
    $Kernel.StandardInput.Flush()
}

function Read-Message {
    param([System.Diagnostics.Process]$Kernel, [int]$TimeoutMilliseconds = 10000)
    $read = $Kernel.StandardOutput.ReadLineAsync()
    if (-not $read.Wait($TimeoutMilliseconds)) {
        throw "timed out waiting for dbgeng-host output"
    }
    $line = $read.Result
    if ($null -eq $line) {
        throw "dbgeng-host stdout closed unexpectedly"
    }
    try {
        return $line | ConvertFrom-Json
    } catch {
        throw "dbgeng-host emitted non-JSON output: $line"
    }
}

function Stop-Kernel {
    param([System.Diagnostics.Process]$Kernel)
    if ($null -eq $Kernel) {
        return
    }
    $Kernel.StandardInput.Close()
    if (-not $Kernel.WaitForExit(10000)) {
        $Kernel.Kill()
        $Kernel.WaitForExit()
        throw "dbgeng-host did not exit after stdin closed"
    }
    $stderr = $Kernel.StandardError.ReadToEnd()
    if ($Kernel.ExitCode -ne 0) {
        throw "dbgeng-host exited with code $($Kernel.ExitCode): $stderr"
    }
    if ($stderr) {
        throw "dbgeng-host wrote unexpected stderr output: $stderr"
    }
}

function Get-WorkerProcess {
    param([System.Diagnostics.Process]$Kernel)
    for ($attempt = 0; $attempt -lt 40; $attempt++) {
        $child = Get-CimInstance Win32_Process -Filter "ParentProcessId = $($Kernel.Id)" -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if ($child) {
            try {
                $worker = [System.Diagnostics.Process]::GetProcessById([int]$child.ProcessId)
                $null = $worker.Handle
                return $worker
            } catch {
            }
        }
        Start-Sleep -Milliseconds 50
    }
    throw "dbgeng-host worker process was not created"
}

function Stop-ProcessObject {
    param([System.Diagnostics.Process]$Process)
    if ($null -eq $Process) {
        return
    }
    try {
        if (-not $Process.HasExited) {
            $Process.Kill()
        }
        $Process.WaitForExit()
    } catch [System.InvalidOperationException] {
    } finally {
        $Process.Dispose()
    }
}

function Start-LaunchedStoppedSession {
    param([string]$Arguments = '10000 0')
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" ' + $Arguments
        Send-Request $kernel @{
            id = 'feature-launch'
            method = 'session.launch'
            params = @{ command_line = $commandLine }
        }
        $sessionId = $null
        $launchResponse = $false
        $stopped = $false
        for ($index = 0; $index -lt 20 -and (-not $launchResponse -or -not $stopped); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-launch') {
                Assert-True $message.ok "feature session.launch failed"
                $sessionId = $message.result.session_id
                $launchResponse = $true
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $sessionId) { $sessionId = $message.session_id }
                $stopped = $true
            }
        }
        Assert-True ($launchResponse -and $stopped -and $sessionId) "feature target did not reach its initial stop"
        return [pscustomobject]@{ Kernel = $kernel; SessionId = $sessionId }
    } catch {
        Stop-Kernel $kernel
        throw
    }
}

function Invoke-StepAndWait {
    param(
        [System.Diagnostics.Process]$Kernel,
        [string]$SessionId,
        [string]$Method,
        [string]$ExpectedKind,
        [psobject]$ExpectedStop
    )
    $requestId = "step-$ExpectedKind"
    Send-Request $Kernel @{ id = $requestId; method = $Method; params = @{ session_id = $SessionId } }
    $acknowledged = $false
    $stop = $null
    for ($index = 0; $index -lt 20 -and (-not $acknowledged -or $null -eq $stop); $index++) {
        $message = Read-Message $Kernel
        if ($message.id -eq $requestId) {
            Assert-True $message.ok "$Method failed"
            Assert-True ($message.result.session.state -eq 'running') "$Method did not publish running state"
            $acknowledged = $true
        } elseif ($message.event -eq 'session.stopped') {
            $stop = $message
        }
    }
    Assert-True ($acknowledged -and $null -ne $stop) "$Method did not complete"
    Assert-True ($stop.data.stop.reason -eq 'step') "$Method used the wrong stop reason"
    Assert-True ($stop.data.stop.step_kind -eq $ExpectedKind) "$Method used the wrong step kind"
    Assert-True ($null -eq $stop.data.stop.breakpoint_id) "$Method exposed a breakpoint"
    Assert-True ($null -eq $stop.data.stop.system_error) "$Method exposed a system error"
    if ($null -eq $stop.data.stop.exception_code) {
        Assert-True ($null -eq $stop.data.stop.exception_address) "$Method exposed an exception address without a code"
        Assert-True ($null -eq $stop.data.stop.first_chance) "$Method exposed an exception chance without a code"
    } else {
        Assert-True ([uint32]$stop.data.stop.exception_code -eq 0x80000004L) "$Method used the wrong exception code"
        Assert-True ($null -ne $stop.data.stop.exception_address) "$Method omitted the single-step exception address"
        Assert-True ($null -ne $stop.data.stop.first_chance) "$Method omitted the single-step exception chance"
    }
    Assert-True ($stop.data.stop.process_id -eq $ExpectedStop.data.stop.process_id) "$Method changed the stopped process"
    Assert-True ($stop.data.stop.engine_process_id -eq $ExpectedStop.data.stop.engine_process_id) "$Method changed the stopped engine process"
    Assert-True ($stop.data.stop.engine_thread_id -eq $ExpectedStop.data.stop.engine_thread_id) "$Method changed the stopped thread"
    return $stop
}

function Test-LaunchExit {
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" 10 7 emit-output'
        Send-Request $kernel @{
            id = 'launch'
            method = 'session.launch'
            params = @{ command_line = $commandLine; initial_directory = (Split-Path -Parent $TargetPath) }
        }
        $sessionId = $null
        $launchSucceeded = $false
        $exited = $false

        for ($index = 0; $index -lt 20 -and -not $exited; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'launch') {
                Assert-True $message.ok "session.launch failed"
                $launchSucceeded = $true
                $sessionId = $message.result.session_id
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $sessionId) { $sessionId = $message.session_id }
                Send-Request $kernel @{ id = "continue-$index"; method = 'session.continue'; params = @{ session_id = $sessionId } }
            } elseif ($message.event -eq 'session.exited') {
                Assert-True ($message.data.session.exit_code -eq 7) "unexpected target exit code"
                $exited = $true
            }
        }

        Assert-True $launchSucceeded "session.launch response was not received"
        Assert-True $exited "target exit event was not received"
        Send-Request $kernel @{ id = 'close'; method = 'session.close'; params = @{ session_id = $sessionId } }
        do {
            $message = Read-Message $kernel
        } until ($message.id -eq 'close')
        Assert-True $message.ok "session.close failed"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-InterruptTerminate {
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" 10000 9'
        Send-Request $kernel @{ id = 'launch'; method = 'session.launch'; params = @{ command_line = $commandLine } }
        $sessionId = $null
        $stage = 'launch'
        $interruptAcknowledged = $false
        $interruptStopped = $false

        for ($index = 0; $index -lt 20 -and $stage -ne 'done'; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'launch') {
                Assert-True $message.ok "session.launch failed"
                $sessionId = $message.result.session_id
            } elseif ($message.event -eq 'session.stopped' -and $stage -eq 'launch') {
                $stage = 'continue'
                Send-Request $kernel @{ id = 'continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
            } elseif ($message.id -eq 'continue') {
                Assert-True $message.ok "session.continue failed"
                $stage = 'status'
                Send-Request $kernel @{ id = 'status'; method = 'session.status'; params = @{} }
            } elseif ($message.id -eq 'status') {
                Assert-True $message.ok "session.status failed while the target was running"
                Assert-True ($message.result.session.state -eq 'running') "session.status did not preserve running state"
                $stage = 'interrupt-pending'
                Send-Request $kernel @{ id = 'interrupt'; method = 'session.interrupt'; params = @{ session_id = $sessionId } }
            } elseif ($message.id -eq 'interrupt') {
                Assert-True $message.ok "session.interrupt failed"
                $interruptAcknowledged = $true
                if ($interruptStopped) {
                    $stage = 'terminate'
                    Send-Request $kernel @{ id = 'terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
                }
            } elseif ($message.event -eq 'session.stopped' -and $stage -eq 'interrupt-pending') {
                $interruptStopped = $true
                if ($interruptAcknowledged) {
                    $stage = 'terminate'
                    Send-Request $kernel @{ id = 'terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
                }
            } elseif ($message.id -eq 'terminate') {
                Assert-True $message.ok "session.terminate failed"
                $stage = 'done'
            } elseif ($message.event -eq 'session.exited') {
                throw "target exited before the interrupt completed"
            }
        }
        Assert-True ($stage -eq 'done') "interrupt/terminate lifecycle did not complete"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-AttachDetach {
    $targetStart = [System.Diagnostics.ProcessStartInfo]::new($TargetPath, '10000 0')
    $targetStart.UseShellExecute = $false
    $targetStart.CreateNoWindow = $true
    $target = [System.Diagnostics.Process]::Start($targetStart)
    $kernel = $null
    try {
        $kernel = Start-Kernel
        Send-Request $kernel @{ id = 'attach'; method = 'session.attach'; params = @{ pid = $target.Id } }
        $sessionId = $null
        $detached = $false

        for ($index = 0; $index -lt 10 -and -not $detached; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'attach') {
                Assert-True $message.ok "session.attach failed"
                $sessionId = $message.result.session_id
            } elseif ($message.event -eq 'session.stopped') {
                Send-Request $kernel @{ id = 'detach'; method = 'session.detach'; params = @{ session_id = $sessionId } }
            } elseif ($message.id -eq 'detach') {
                Assert-True $message.ok "session.detach failed"
                $detached = $true
            }
        }

        Assert-True $detached "attach/detach lifecycle did not complete"
        Start-Sleep -Milliseconds 200
        Assert-True (-not $target.HasExited) "attached target exited after detach"
    } finally {
        if (-not $target.HasExited) {
            $target.Kill()
            $target.WaitForExit()
        }
        Stop-Kernel $kernel
    }
}

function Test-SessionIsolation {
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" 10000 0'
        Send-Request $kernel @{ id = 'launch-1'; method = 'session.launch'; params = @{ command_line = $commandLine } }
        $firstSessionId = $null
        $secondSessionId = $null
        $stage = 'first-launch'

        for ($index = 0; $index -lt 30 -and $stage -ne 'done'; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'launch-1') {
                Assert-True $message.ok "first session.launch failed"
                $firstSessionId = $message.result.session_id
            } elseif ($message.event -eq 'session.stopped' -and $stage -eq 'first-launch') {
                if (-not $firstSessionId) { $firstSessionId = $message.session_id }
                $stage = 'first-terminate'
                Send-Request $kernel @{
                    id = 'terminate-1'
                    method = 'session.terminate'
                    params = @{ session_id = $firstSessionId }
                }
            } elseif ($message.id -eq 'terminate-1') {
                Assert-True $message.ok "first session.terminate failed"
                $stage = 'second-launch'
                Send-Request $kernel @{
                    id = 'launch-2'
                    method = 'session.launch'
                    params = @{ command_line = $commandLine }
                }
            } elseif ($message.id -eq 'launch-2') {
                Assert-True $message.ok "second session.launch failed"
                $secondSessionId = $message.result.session_id
                Assert-True ($secondSessionId -ne $firstSessionId) "session IDs were reused"
            } elseif ($message.event -eq 'session.stopped' -and $stage -eq 'second-launch') {
                if (-not $secondSessionId) { $secondSessionId = $message.session_id }
                $stage = 'stale-command'
                Send-Request $kernel @{
                    id = 'stale-continue'
                    method = 'session.continue'
                    params = @{ session_id = $firstSessionId }
                }
            } elseif ($message.id -eq 'stale-continue') {
                Assert-True (-not $message.ok) "stale session command unexpectedly succeeded"
                Assert-True ($message.error.code -eq 'session_mismatch') "stale command returned the wrong error"
                $stage = 'second-terminate'
                Send-Request $kernel @{
                    id = 'terminate-2'
                    method = 'session.terminate'
                    params = @{ session_id = $secondSessionId }
                }
            } elseif ($message.id -eq 'terminate-2') {
                Assert-True $message.ok "second session.terminate failed"
                $stage = 'done'
            }
        }
        Assert-True ($stage -eq 'done') "session isolation lifecycle did not complete"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-CleanupIsolation {
    $commandLine = '"' + $TargetPath + '" 10000 0'

    $launchKernel = $null
    $launchedProcessId = $null
    $launchedProcess = $null
    try {
        $launchKernel = Start-Kernel
        Send-Request $launchKernel @{ id = 'launch-eof'; method = 'session.launch'; params = @{ command_line = $commandLine } }

        for ($index = 0; $index -lt 10 -and -not $launchedProcessId; $index++) {
            $message = Read-Message $launchKernel
            if ($message.id -eq 'launch-eof') {
                Assert-True $message.ok "session.launch failed before EOF cleanup"
            } elseif ($message.event -eq 'session.stopped') {
                $launchedProcessId = [int]$message.data.session.process_id
                $launchedProcess = [System.Diagnostics.Process]::GetProcessById($launchedProcessId)
                $null = $launchedProcess.Handle
            }
        }
        Assert-True ($null -ne $launchedProcessId) "launched target did not reach its initial stop"

        Stop-Kernel $launchKernel
        Assert-True ($launchedProcess.WaitForExit(2000)) "launched target survived normal host shutdown"
    } finally {
        if ($launchKernel -and -not $launchKernel.HasExited) {
            $launchKernel.Kill()
            $launchKernel.WaitForExit()
        }
        Stop-ProcessObject $launchedProcess
    }

    $attachedStart = [System.Diagnostics.ProcessStartInfo]::new($TargetPath, '5000 37')
    $attachedStart.UseShellExecute = $false
    $attachedStart.CreateNoWindow = $true
    $attachedTarget = [System.Diagnostics.Process]::Start($attachedStart)
    $attachKernel = $null
    try {
        $attachKernel = Start-Kernel
        Send-Request $attachKernel @{ id = 'attach-eof'; method = 'session.attach'; params = @{ pid = $attachedTarget.Id } }
        $attached = $false

        for ($index = 0; $index -lt 10 -and -not $attached; $index++) {
            $message = Read-Message $attachKernel
            if ($message.id -eq 'attach-eof') {
                Assert-True $message.ok "session.attach failed before EOF cleanup"
            } elseif ($message.event -eq 'session.stopped') {
                $attached = $true
            }
        }
        Assert-True $attached "attached target did not reach its initial stop"

        Stop-Kernel $attachKernel
        Assert-True ($attachedTarget.WaitForExit(8000)) "attached target did not resume after host shutdown"
        Assert-True ($attachedTarget.ExitCode -eq 37) "attached target did not exit normally after host shutdown"
    } finally {
        if ($attachKernel -and -not $attachKernel.HasExited) {
            $attachKernel.Kill()
            $attachKernel.WaitForExit()
        }
        if (-not $attachedTarget.HasExited) {
            $attachedTarget.Kill()
            $attachedTarget.WaitForExit()
        }
    }

    $crashKernel = $null
    $crashTargetId = $null
    $crashTarget = $null
    try {
        $crashKernel = Start-Kernel
        $crashCommandLine = '"' + $TargetPath + '" 10000 23'
        Send-Request $crashKernel @{
            id = 'launch-crash'
            method = 'session.launch'
            params = @{ command_line = $crashCommandLine }
        }

        for ($index = 0; $index -lt 10 -and -not $crashTargetId; $index++) {
            $message = Read-Message $crashKernel
            if ($message.id -eq 'launch-crash') {
                Assert-True $message.ok "session.launch failed before crash isolation check"
            } elseif ($message.event -eq 'session.stopped') {
                $crashTargetId = [int]$message.data.session.process_id
            }
        }
        Assert-True ($null -ne $crashTargetId) "crash-isolation target did not reach its initial stop"

        $crashTarget = Get-Process -Id $crashTargetId
        $null = $crashTarget.Handle
        $crashKernel.Kill()
        $crashKernel.WaitForExit()
        Assert-True ($crashTarget.WaitForExit(5000)) "launched target survived after the frontend was terminated"
    } finally {
        if ($crashKernel -and -not $crashKernel.HasExited) {
            $crashKernel.Kill()
            $crashKernel.WaitForExit()
        }
        Stop-ProcessObject $crashTarget
    }

    $attachCrashStart = [System.Diagnostics.ProcessStartInfo]::new($TargetPath, '8000 41')
    $attachCrashStart.UseShellExecute = $false
    $attachCrashStart.CreateNoWindow = $true
    $attachCrashTarget = [System.Diagnostics.Process]::Start($attachCrashStart)
    $attachCrashKernel = $null
    $attachCrashWorker = $null
    try {
        $attachCrashKernel = Start-Kernel
        $attachCrashWorker = Get-WorkerProcess $attachCrashKernel
        Send-Request $attachCrashKernel @{
            id = 'attach-crash'
            method = 'session.attach'
            params = @{ pid = $attachCrashTarget.Id }
        }

        $attached = $false
        for ($index = 0; $index -lt 10 -and -not $attached; $index++) {
            $message = Read-Message $attachCrashKernel
            if ($message.id -eq 'attach-crash') {
                Assert-True $message.ok "session.attach failed before frontend termination"
            } elseif ($message.event -eq 'session.stopped') {
                $attached = $true
            }
        }
        Assert-True $attached "attached target did not stop before frontend termination"

        $attachCrashKernel.Kill()
        $attachCrashKernel.WaitForExit()
        Assert-True ($attachCrashTarget.WaitForExit(12000)) "attached target did not resume after frontend termination"
        Assert-True ($attachCrashTarget.ExitCode -eq 41) "attached target exit code changed after frontend termination"
    } finally {
        if ($attachCrashKernel -and -not $attachCrashKernel.HasExited) {
            $attachCrashKernel.Kill()
            $attachCrashKernel.WaitForExit()
        }
        if (-not $attachCrashTarget.HasExited) {
            $attachCrashTarget.Kill()
            $attachCrashTarget.WaitForExit()
        }
        Stop-ProcessObject $attachCrashWorker
    }
}

function Test-ProbeIsolation {
    $previousRuntime = $env:DBGENG_CLI_RUNTIME_DIR
    $temporaryRuntime = Join-Path ([System.IO.Path]::GetTempPath()) ("dbgeng-cli-probe-" + [guid]::NewGuid())
    $kernel = $null
    try {
        [System.IO.Directory]::CreateDirectory($temporaryRuntime) | Out-Null
        Copy-Item -LiteralPath (Join-Path $RuntimeDirectory 'dbgeng.dll') -Destination $temporaryRuntime
        $env:DBGENG_CLI_RUNTIME_DIR = $temporaryRuntime
        $kernel = Start-Kernel

        Send-Request $kernel @{ id = 'probe-1'; method = 'probe'; params = @{} }
        $first = Read-Message $kernel
        Assert-True $first.ok "initial probe failed"
        Assert-True $first.result.dbgeng.available "initial probe did not find the isolated runtime"

        Move-Item -LiteralPath (Join-Path $temporaryRuntime 'dbgeng.dll') -Destination (Join-Path $temporaryRuntime 'dbgeng.disabled')
        Send-Request $kernel @{ id = 'probe-2'; method = 'probe'; params = @{} }
        $second = Read-Message $kernel
        Assert-True $second.ok "second probe request failed"
        Assert-True $second.result.dbgeng.available "probe was recomputed after the session worker started"
        Assert-True ($second.result.dbgeng.dll_path -eq $first.result.dbgeng.dll_path) "probe runtime path changed within one worker"
        Assert-True ($second.result.dbgeng.file_version -eq $first.result.dbgeng.file_version) "probe version changed within one worker"
    } finally {
        if ($kernel) {
            Stop-Kernel $kernel
        }
        $env:DBGENG_CLI_RUNTIME_DIR = $previousRuntime
        if ([System.IO.Directory]::Exists($temporaryRuntime)) {
            [System.IO.Directory]::Delete($temporaryRuntime, $true)
        }
    }
}

function Test-HostProtection {
    $kernel = $null
    $workerProcess = $null
    $completed = $false
    try {
        $kernel = Start-Kernel
        $workerProcess = Get-WorkerProcess $kernel
        Send-Request $kernel @{ id = 'attach-supervisor'; method = 'session.attach'; params = @{ pid = $kernel.Id } }
        $message = Read-Message $kernel 3000
        Assert-True (-not $message.ok) "session.attach unexpectedly accepted the supervisor process"
        Assert-True ($message.error.code -eq 'invalid_target') "supervisor attach returned the wrong error"

        Send-Request $kernel @{ id = 'status-after-reject'; method = 'session.status'; params = @{} }
        $status = Read-Message $kernel 3000
        Assert-True ($status.id -eq 'status-after-reject' -and $status.ok) "host became unresponsive after rejecting self-attach"
        $completed = $true
    } finally {
        if ($completed) {
            try {
                Stop-Kernel $kernel
            } finally {
                Stop-ProcessObject $workerProcess
            }
        } else {
            Stop-ProcessObject $workerProcess
            if ($kernel -and -not $kernel.HasExited) {
                $kernel.Kill()
                $kernel.WaitForExit()
            }
        }
    }
}

function Test-EventFairness {
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" 10000 0'
        Send-Request $kernel @{ id = 'launch-fairness'; method = 'session.launch'; params = @{ command_line = $commandLine } }
        $requestCount = 240
        for ($index = 0; $index -lt $requestCount; $index++) {
            Send-Request $kernel @{ id = "status-$index"; method = 'session.status'; params = @{} }
        }

        $sessionId = $null
        $stopped = $false
        $successfulStatusesBeforeStop = 0
        for ($index = 0; $index -lt 500 -and -not $stopped; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'launch-fairness') {
                Assert-True $message.ok "session.launch failed during fairness test"
                $sessionId = $message.result.session_id
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $sessionId) { $sessionId = $message.session_id }
                $stopped = $true
            } elseif ($message.id -like 'status-*' -and $message.ok) {
                $successfulStatusesBeforeStop++
            }
        }
        Assert-True $stopped "initial debug event was starved by queued status requests"

        Send-Request $kernel @{ id = 'terminate-fairness'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        $terminated = $false
        for ($index = 0; $index -lt 500 -and -not $terminated; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'terminate-fairness') {
                Assert-True $message.ok "session.terminate failed after fairness test"
                $terminated = $true
            }
        }
        Assert-True $terminated "session.terminate response was not received after fairness test"
        Assert-True ($successfulStatusesBeforeStop -lt 120) "queued commands starved the initial debug event"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-InputValidation {
    $kernel = Start-Kernel
    try {
        $kernel.StandardInput.WriteLine('{"id":"nul-command","method":"session.launch","params":{"command_line":"\u0000ignored"}}')
        $kernel.StandardInput.Flush()
        $commandResponse = Read-Message $kernel

        $commandLine = '"' + $TargetPath + '" 10000 0'
        $encodedCommandLine = $commandLine | ConvertTo-Json -Compress
        $kernel.StandardInput.WriteLine('{"id":"nul-directory","method":"session.launch","params":{"command_line":' + $encodedCommandLine + ',"initial_directory":"\u0000"}}')
        $kernel.StandardInput.Flush()
        $directoryResponse = Read-Message $kernel

        $kernel.StandardInput.WriteLine('{"id":"nul-breakpoint","method":"session.breakpoint.add","params":{"session_id":"unused","expression":"\u0000"}}')
        $kernel.StandardInput.Flush()
        $nulBreakpoint = Read-Message $kernel

        $longExpression = 'a' * 4097
        Send-Request $kernel @{
            id = 'long-breakpoint'
            method = 'session.breakpoint.add'
            params = @{ session_id = 'unused'; expression = $longExpression }
        }
        $longBreakpoint = Read-Message $kernel

        Send-Request $kernel @{
            id = 'negative-breakpoint-id'
            method = 'session.breakpoint.remove'
            params = @{ session_id = 'unused'; breakpoint_id = -1 }
        }
        $negativeBreakpointId = Read-Message $kernel

        Send-Request $kernel @{
            id = 'large-breakpoint-id'
            method = 'session.breakpoint.remove'
            params = @{ session_id = 'unused'; breakpoint_id = 4294967296 }
        }
        $largeBreakpointId = Read-Message $kernel

        Send-Request $kernel @{
            id = 'null-register-name'
            method = 'session.registers.read'
            params = @{ session_id = 'unused'; name = $null }
        }
        $nullRegisterName = Read-Message $kernel

        $featureRequests = @(
            @{ method = 'session.breakpoint.add'; params = @{ session_id = 'unused'; expression = 'x' } },
            @{ method = 'session.breakpoint.list'; params = @{ session_id = 'unused' } },
            @{ method = 'session.breakpoint.enable'; params = @{ session_id = 'unused'; breakpoint_id = 0 } },
            @{ method = 'session.breakpoint.disable'; params = @{ session_id = 'unused'; breakpoint_id = 0 } },
            @{ method = 'session.breakpoint.remove'; params = @{ session_id = 'unused'; breakpoint_id = 0 } },
            @{ method = 'session.step_into'; params = @{ session_id = 'unused' } },
            @{ method = 'session.step_over'; params = @{ session_id = 'unused' } },
            @{ method = 'session.step_out'; params = @{ session_id = 'unused' } },
            @{ method = 'session.registers.read'; params = @{ session_id = 'unused' } }
        )
        foreach ($featureRequest in $featureRequests) {
            Send-Request $kernel @{ id = $null; method = $featureRequest.method; params = $featureRequest.params }
            $nullIdResponse = Read-Message $kernel
            Assert-True (-not $nullIdResponse.ok -and $nullIdResponse.error.code -eq 'invalid_params') "$($featureRequest.method) accepted a null request ID"

            $paramsWithUnknown = $featureRequest.params.Clone()
            $paramsWithUnknown.unexpected = 1
            Send-Request $kernel @{ id = "unknown-$($featureRequest.method)"; method = $featureRequest.method; params = $paramsWithUnknown }
            $unknownResponse = Read-Message $kernel
            Assert-True (-not $unknownResponse.ok -and $unknownResponse.error.code -eq 'invalid_params') "$($featureRequest.method) accepted an unknown parameter"
        }

        Assert-True (-not $commandResponse.ok -and $commandResponse.error.code -eq 'invalid_params') "embedded NUL command line was not rejected during validation"
        Assert-True (-not $directoryResponse.ok -and $directoryResponse.error.code -eq 'invalid_params') "embedded NUL initial directory was not rejected during validation"
        Assert-True (-not $nulBreakpoint.ok -and $nulBreakpoint.error.code -eq 'invalid_params') "embedded NUL breakpoint expression was not rejected during validation"
        Assert-True (-not $longBreakpoint.ok -and $longBreakpoint.error.code -eq 'invalid_params') "oversized breakpoint expression was not rejected during validation"
        Assert-True (-not $negativeBreakpointId.ok -and $negativeBreakpointId.error.code -eq 'invalid_params') "negative breakpoint ID was not rejected during validation"
        Assert-True (-not $largeBreakpointId.ok -and $largeBreakpointId.error.code -eq 'invalid_params') "oversized breakpoint ID was not rejected during validation"
        Assert-True (-not $nullRegisterName.ok -and $nullRegisterName.error.code -eq 'session_not_found') "null register name did not request all registers"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-DebugFeatureIsolation {
    $first = Start-LaunchedStoppedSession
    $kernel = $first.Kernel
    $firstSessionId = $first.SessionId
    try {
        Send-Request $kernel @{ id = 'feature-probe'; method = 'probe'; params = @{} }
        $probe = Read-Message $kernel
        Assert-True $probe.ok "feature probe failed"
        Assert-True ($probe.result.capabilities -contains 'session.breakpoints') "breakpoint capability was missing"
        Assert-True ($probe.result.capabilities -contains 'session.stepping') "stepping capability was missing"
        Assert-True ($probe.result.capabilities -contains 'session.registers') "register capability was missing"

        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        Send-Request $kernel @{
            id = 'feature-first-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $firstSessionId; expression = "$module!dbgeng_cli_breakpoint_leaf" }
        }
        $firstAdded = Read-Message $kernel
        Assert-True $firstAdded.ok "first-session breakpoint add failed"
        $firstBreakpointId = [uint32]$firstAdded.result.breakpoint.id

        Send-Request $kernel @{
            id = 'feature-first-terminate'
            method = 'session.terminate'
            params = @{ session_id = $firstSessionId }
        }
        do { $firstTerminated = Read-Message $kernel } until ($firstTerminated.id -eq 'feature-first-terminate')
        Assert-True $firstTerminated.ok "first feature session termination failed"

        $commandLine = '"' + $TargetPath + '" 10000 0'
        Send-Request $kernel @{
            id = 'feature-second-launch'
            method = 'session.launch'
            params = @{ command_line = $commandLine }
        }
        $secondSessionId = $null
        $secondLaunch = $false
        $secondStopped = $false
        for ($index = 0; $index -lt 20 -and (-not $secondLaunch -or -not $secondStopped); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-second-launch') {
                Assert-True $message.ok "second feature session launch failed"
                $secondSessionId = $message.result.session_id
                $secondLaunch = $true
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $secondSessionId) { $secondSessionId = $message.session_id }
                $secondStopped = $true
            }
        }
        Assert-True ($secondLaunch -and $secondStopped -and $secondSessionId) "second feature session did not stop"

        Send-Request $kernel @{
            id = 'feature-second-list'
            method = 'session.breakpoint.list'
            params = @{ session_id = $secondSessionId }
        }
        $secondList = Read-Message $kernel
        Assert-True ($secondList.ok -and @($secondList.result.breakpoints).Count -eq 0) "breakpoints leaked into the second session"

        Send-Request $kernel @{
            id = 'feature-stale-session'
            method = 'session.breakpoint.list'
            params = @{ session_id = $firstSessionId }
        }
        $staleSession = Read-Message $kernel
        Assert-True (-not $staleSession.ok -and $staleSession.error.code -eq 'session_mismatch') "stale session ID returned the wrong error"

        Send-Request $kernel @{
            id = 'feature-stale-breakpoint'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $secondSessionId; breakpoint_id = $firstBreakpointId }
        }
        $staleBreakpoint = Read-Message $kernel
        Assert-True (-not $staleBreakpoint.ok -and $staleBreakpoint.error.code -eq 'breakpoint_not_found') "old breakpoint ID affected the second session"

        Send-Request $kernel @{
            id = 'feature-zero-breakpoint'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $secondSessionId; breakpoint_id = 0 }
        }
        $zeroBreakpoint = Read-Message $kernel
        Assert-True (-not $zeroBreakpoint.ok -and $zeroBreakpoint.error.code -eq 'breakpoint_not_found') "breakpoint ID zero was rejected by parameter validation"

        Send-Request $kernel @{
            id = 'feature-missing-register'
            method = 'session.registers.read'
            params = @{ session_id = $secondSessionId; name = '__dbgeng_cli_missing_register__' }
        }
        $missingRegister = Read-Message $kernel
        Assert-True (-not $missingRegister.ok -and $missingRegister.error.code -eq 'register_not_found') "missing register returned the wrong error"

        Send-Request $kernel @{ id = 'feature-status'; method = 'session.status'; params = @{} }
        $status = Read-Message $kernel
        Assert-True ($status.ok -and $status.result.session.state -eq 'stopped') "failed feature request corrupted stopped state"

        Send-Request $kernel @{
            id = 'feature-running'
            method = 'session.continue'
            params = @{ session_id = $secondSessionId }
        }
        do { $running = Read-Message $kernel } until ($running.id -eq 'feature-running')
        Assert-True ($running.ok -and $running.result.session.state -eq 'running') "second feature session did not start running"

        $runningRequests = @(
            @{ id = 'running-breakpoint-add'; method = 'session.breakpoint.add'; params = @{ session_id = $secondSessionId; expression = "$module!dbgeng_cli_breakpoint_leaf" } },
            @{ id = 'running-breakpoints'; method = 'session.breakpoint.list'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-breakpoint-enable'; method = 'session.breakpoint.enable'; params = @{ session_id = $secondSessionId; breakpoint_id = 0 } },
            @{ id = 'running-breakpoint-disable'; method = 'session.breakpoint.disable'; params = @{ session_id = $secondSessionId; breakpoint_id = 0 } },
            @{ id = 'running-breakpoint-remove'; method = 'session.breakpoint.remove'; params = @{ session_id = $secondSessionId; breakpoint_id = 0 } },
            @{ id = 'running-registers'; method = 'session.registers.read'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-into'; method = 'session.step_into'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-over'; method = 'session.step_over'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-out'; method = 'session.step_out'; params = @{ session_id = $secondSessionId } }
        )
        foreach ($request in $runningRequests) {
            Send-Request $kernel $request
            $response = Read-Message $kernel
            Assert-True ($response.id -eq $request.id) "running-state response ordering changed unexpectedly"
            Assert-True (-not $response.ok -and $response.error.code -eq 'invalid_state') "$($request.method) accepted a running session"
        }

        Send-Request $kernel @{
            id = 'feature-interrupt'
            method = 'session.interrupt'
            params = @{ session_id = $secondSessionId }
        }
        $interruptAck = $false
        $interruptStop = $false
        for ($index = 0; $index -lt 20 -and (-not $interruptAck -or -not $interruptStop); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-interrupt') {
                Assert-True $message.ok "feature interrupt failed"
                $interruptAck = $true
            } elseif ($message.event -eq 'session.stopped') {
                $interruptStop = $true
            }
        }
        Assert-True ($interruptAck -and $interruptStop) "feature interrupt did not return to stopped state"

        Send-Request $kernel @{
            id = 'feature-second-terminate'
            method = 'session.terminate'
            params = @{ session_id = $secondSessionId }
        }
        do { $secondTerminated = Read-Message $kernel } until ($secondTerminated.id -eq 'feature-second-terminate')
        Assert-True $secondTerminated.ok "second feature session termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-Breakpoints {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        $expression = "$module!dbgeng_cli_breakpoint_leaf"

        Send-Request $kernel @{
            id = 'bp-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $expression }
        }
        $added = Read-Message $kernel
        Assert-True ($added.id -eq 'bp-add' -and $added.ok) "breakpoint add failed"
        Assert-True ($added.result.breakpoint.expression -eq $expression) "breakpoint expression changed"
        Assert-True $added.result.breakpoint.enabled "new breakpoint was not enabled"
        Assert-True (-not $added.result.breakpoint.deferred) "exported symbol breakpoint stayed deferred"
        Assert-True ($added.result.breakpoint.offset -match '^0x[0-9a-f]+$') "breakpoint offset was not hexadecimal"
        $breakpointId = [uint32]$added.result.breakpoint.id

        Send-Request $kernel @{
            id = 'bp-add-address'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $added.result.breakpoint.offset }
        }
        $absolute = Read-Message $kernel
        Assert-True ($absolute.ok -and -not $absolute.result.breakpoint.deferred) "absolute-address breakpoint failed"
        Assert-True ($absolute.result.breakpoint.offset -eq $added.result.breakpoint.offset) "absolute breakpoint resolved to the wrong offset"
        $absoluteId = [uint32]$absolute.result.breakpoint.id

        $deferredExpression = 'dbgeng_cli_missing_module!dbgeng_cli_missing_symbol'
        Send-Request $kernel @{
            id = 'bp-add-deferred'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $deferredExpression }
        }
        $deferred = Read-Message $kernel
        Assert-True ($deferred.ok -and $deferred.result.breakpoint.deferred) "unresolved symbol breakpoint was not deferred"
        Assert-True ($null -eq $deferred.result.breakpoint.offset) "deferred breakpoint exposed an offset"
        $deferredId = [uint32]$deferred.result.breakpoint.id

        Send-Request $kernel @{ id = 'bp-list'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listed = Read-Message $kernel
        Assert-True ($listed.ok -and @($listed.result.breakpoints).Count -eq 3) "breakpoint list did not contain all user breakpoints"
        $listedIds = @($listed.result.breakpoints | ForEach-Object { [uint32]$_.id })
        Assert-True ($listedIds -contains $breakpointId) "breakpoint list omitted the symbol breakpoint"
        Assert-True ($listedIds -contains $absoluteId) "breakpoint list omitted the absolute breakpoint"
        Assert-True ($listedIds -contains $deferredId) "breakpoint list omitted the deferred breakpoint"

        foreach ($temporaryId in @($absoluteId, $deferredId)) {
            Send-Request $kernel @{
                id = "bp-remove-$temporaryId"
                method = 'session.breakpoint.remove'
                params = @{ session_id = $sessionId; breakpoint_id = $temporaryId }
            }
            $temporaryRemoved = Read-Message $kernel
            Assert-True ($temporaryRemoved.ok -and [uint32]$temporaryRemoved.result.breakpoint_id -eq $temporaryId) "temporary breakpoint remove failed"
        }

        Send-Request $kernel @{
            id = 'bp-disable'
            method = 'session.breakpoint.disable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $disabled = Read-Message $kernel
        Assert-True ($disabled.ok -and -not $disabled.result.breakpoint.enabled) "breakpoint disable failed"

        Send-Request $kernel @{
            id = 'bp-enable'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $enabled = Read-Message $kernel
        Assert-True ($enabled.ok -and $enabled.result.breakpoint.enabled) "breakpoint enable failed"

        Send-Request $kernel @{
            id = 'bp-enable-again'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $enabledAgain = Read-Message $kernel
        Assert-True ($enabledAgain.ok -and $enabledAgain.result.breakpoint.enabled) "breakpoint enable was not idempotent"

        Send-Request $kernel @{ id = 'bp-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $continued = $false
        $hit = $false
        for ($index = 0; $index -lt 20 -and (-not $continued -or -not $hit); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'bp-continue') {
                Assert-True $message.ok "continue to breakpoint failed"
                $continued = $true
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "breakpoint hit used the wrong stop reason"
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $breakpointId) "wrong breakpoint stopped execution"
                $hit = $true
            }
        }
        Assert-True ($continued -and $hit) "target did not hit the user breakpoint"

        Send-Request $kernel @{
            id = 'bp-remove'
            method = 'session.breakpoint.remove'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $removed = Read-Message $kernel
        Assert-True ($removed.ok -and [uint32]$removed.result.breakpoint_id -eq $breakpointId) "breakpoint remove failed"

        Send-Request $kernel @{ id = 'bp-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'bp-terminate')
        Assert-True $terminated.ok "breakpoint target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-Registers {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        Send-Request $kernel @{ id = 'registers-all'; method = 'session.registers.read'; params = @{ session_id = $sessionId } }
        $all = Read-Message $kernel
        Assert-True ($all.id -eq 'registers-all' -and $all.ok) "reading all registers failed"
        $registers = @($all.result.registers)
        Assert-True ($registers.Count -gt 0) "register result was empty"
        foreach ($register in $registers) {
            Assert-True ($register.name -is [string] -and $register.name.Length -gt 0) "register name was empty"
            Assert-True ($register.type -match '^(int8|int16|int32|int64|float32|float64|float80|float82|float128|vector64|vector128)$') "register type was invalid"
            Assert-True ($register.value -match '^0x[0-9a-f]+$') "register value was not hexadecimal"
        }

        Send-Request $kernel @{
            id = 'registers-null-name'
            method = 'session.registers.read'
            params = @{ session_id = $sessionId; name = $null }
        }
        $nullName = Read-Message $kernel
        Assert-True ($nullName.id -eq 'registers-null-name' -and $nullName.ok) "reading all registers with a null name failed"
        $nullNameRegisters = @($nullName.result.registers)
        Assert-True ($nullNameRegisters.Count -eq $registers.Count) "null register name returned a different register count"
        for ($index = 0; $index -lt $registers.Count; $index++) {
            Assert-True ([uint32]$nullNameRegisters[$index].index -eq [uint32]$registers[$index].index) "null register name changed register index at position $index"
            Assert-True ($nullNameRegisters[$index].name -eq $registers[$index].name) "null register name changed register name at position $index"
            Assert-True ($nullNameRegisters[$index].type -eq $registers[$index].type) "null register name changed register type at position $index"
            Assert-True ($nullNameRegisters[$index].value -eq $registers[$index].value) "null register name changed register value at position $index"
        }

        $selected = $registers[0]
        Send-Request $kernel @{
            id = 'register-one'
            method = 'session.registers.read'
            params = @{ session_id = $sessionId; name = $selected.name }
        }
        $one = Read-Message $kernel
        Assert-True ($one.ok -and @($one.result.registers).Count -eq 1) "named register read did not return one item"
        Assert-True ([uint32]$one.result.registers[0].index -eq [uint32]$selected.index) "named register returned the wrong index"
        Assert-True ($one.result.registers[0].value -eq $selected.value) "named register value changed while stopped"

        Send-Request $kernel @{
            id = 'register-missing'
            method = 'session.registers.read'
            params = @{ session_id = $sessionId; name = '__dbgeng_cli_missing_register__' }
        }
        $missing = Read-Message $kernel
        Assert-True (-not $missing.ok -and $missing.error.code -eq 'register_not_found') "unknown register returned the wrong error"

        Send-Request $kernel @{ id = 'register-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'register-terminate')
        Assert-True $terminated.ok "register target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-StepBasic {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        Send-Request $kernel @{
            id = 'step-bp-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = "$module!dbgeng_cli_breakpoint_leaf" }
        }
        $added = Read-Message $kernel
        Assert-True $added.ok "step breakpoint add failed"

        Send-Request $kernel @{ id = 'step-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $hit = $false
        for ($index = 0; $index -lt 20 -and -not $hit; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'step-continue') {
                Assert-True $message.ok "step continue failed"
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "step setup did not hit the breakpoint"
                $hitStop = $message
                $hit = $true
            }
        }
        Assert-True $hit "step setup breakpoint was not hit"

        $intoStop = Invoke-StepAndWait $kernel $sessionId 'session.step_into' 'into' $hitStop
        $null = Invoke-StepAndWait $kernel $sessionId 'session.step_over' 'over' $intoStop

        Send-Request $kernel @{ id = 'step-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'step-terminate')
        Assert-True $terminated.ok "step target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}

function Test-StepOut {
    $session = Start-LaunchedStoppedSession '0 0'
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        Send-Request $kernel @{ id = 'out-unavailable'; method = 'session.step_out'; params = @{ session_id = $sessionId } }
        $unavailable = Read-Message $kernel
        Assert-True (-not $unavailable.ok -and $unavailable.error.code -eq 'step_not_available') "initial step-out was not rejected"

        Send-Request $kernel @{ id = 'out-status'; method = 'session.status'; params = @{} }
        $status = Read-Message $kernel
        Assert-True ($status.ok -and $status.result.session.state -eq 'stopped') "failed step-out changed session state"

        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        $ids = @{}
        foreach ($name in @('leaf', 'nested')) {
            Send-Request $kernel @{
                id = "out-add-$name"
                method = 'session.breakpoint.add'
                params = @{ session_id = $sessionId; expression = "$module!dbgeng_cli_breakpoint_$name" }
            }
            $added = Read-Message $kernel
            Assert-True $added.ok "step-out breakpoint add failed for $name"
            $ids[$name] = [uint32]$added.result.breakpoint.id
        }

        Send-Request $kernel @{ id = 'out-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $leafHit = $false
        for ($index = 0; $index -lt 20 -and -not $leafHit; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-continue') {
                Assert-True $message.ok "continue to leaf failed"
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $ids.leaf) "leaf breakpoint was not first"
                $leafHit = $true
            }
        }
        Assert-True $leafHit "leaf breakpoint was not hit"

        Send-Request $kernel @{ id = 'out-interrupted'; method = 'session.step_out'; params = @{ session_id = $sessionId } }
        $acknowledged = $false
        $nestedHit = $false
        $nestedStop = $null
        for ($index = 0; $index -lt 20 -and (-not $acknowledged -or -not $nestedHit); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-interrupted') {
                Assert-True $message.ok "interrupted step-out request failed"
                $acknowledged = $true
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "nested breakpoint reason was hidden by step-out"
                Assert-True ($null -eq $message.data.stop.step_kind) "interrupted step-out reported completion"
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $ids.nested) "nested breakpoint did not interrupt step-out"
                $nestedStop = $message
                $nestedHit = $true
            }
        }
        Assert-True ($acknowledged -and $nestedHit) "nested breakpoint did not interrupt step-out"

        Send-Request $kernel @{ id = 'out-list'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listed = Read-Message $kernel
        Assert-True ($listed.ok -and @($listed.result.breakpoints).Count -eq 2) "internal step-out breakpoint was exposed"

        Send-Request $kernel @{
            id = 'out-disable-nested'
            method = 'session.breakpoint.disable'
            params = @{ session_id = $sessionId; breakpoint_id = $ids.nested }
        }
        $disabled = Read-Message $kernel
        Assert-True ($disabled.ok -and -not $disabled.result.breakpoint.enabled) "nested breakpoint disable failed"

        $null = Invoke-StepAndWait $kernel $sessionId 'session.step_out' 'out' $nestedStop

        Send-Request $kernel @{ id = 'out-list-after'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listedAfter = Read-Message $kernel
        Assert-True ($listedAfter.ok -and @($listedAfter.result.breakpoints).Count -eq 2) "completed step-out exposed an internal breakpoint"

        Send-Request $kernel @{ id = 'out-finish'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $finishAck = $false
        $exited = $false
        for ($index = 0; $index -lt 30 -and (-not $finishAck -or -not $exited); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-finish') {
                Assert-True $message.ok "final continue failed"
                $finishAck = $true
            } elseif ($message.event -eq 'session.stopped') {
                throw "a hidden step-out breakpoint stopped later execution"
            } elseif ($message.event -eq 'session.exited') {
                $exited = $true
            }
        }
        Assert-True ($finishAck -and $exited) "step-out target did not exit cleanly"

        Send-Request $kernel @{ id = 'out-close'; method = 'session.close'; params = @{ session_id = $sessionId } }
        do { $closed = Read-Message $kernel } until ($closed.id -eq 'out-close')
        Assert-True $closed.ok "step-out session close failed"
    } finally {
        Stop-Kernel $kernel
    }
}

try {
    switch ($Scenario) {
        'launch-exit' { Test-LaunchExit }
        'interrupt-terminate' { Test-InterruptTerminate }
        'attach-detach' { Test-AttachDetach }
        'isolation' { Test-SessionIsolation }
        'cleanup-isolation' { Test-CleanupIsolation }
        'probe-isolation' { Test-ProbeIsolation }
        'host-protection' { Test-HostProtection }
        'event-fairness' { Test-EventFairness }
        'input-validation' { Test-InputValidation }
        'breakpoints' { Test-Breakpoints }
        'registers' { Test-Registers }
        'step-basic' { Test-StepBasic }
        'step-out' { Test-StepOut }
        'debug-feature-isolation' { Test-DebugFeatureIsolation }
    }
} catch {
    Write-Error "$($_.Exception.Message)`n$($_.ScriptStackTrace)"
    exit 1
}
