# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's Settings visit reports (settings-shown / settings-closed, ADR 0087)
# when their delivery fails. On the protected runtime each delivery can run gesher-app
# elevated, which asks Windows for administrator approval. A device status a later attempt
# can get past (as TransientDeviceStatus in private_device_launcher.cc) comes only after
# an approved prompt, so it is retried once, after a longer delay, since that retry is a
# new prompt; a background worker that failed or returned no result is retried with
# growing delays; a declined approval (ERROR_CANCELLED, 1223), one Windows could not give
# (ERROR_ELEVATION_REQUIRED, 740), one left unanswered until the worker's timeout, and
# every other exit code end the report after one attempt. On the legacy runtime, where no
# attempt asks for approval, other failures are retried a bounded number of times with
# growing delays. No failure asks again every second. Runs the production functions; the
# device boundary is a scripted worker everywhere, and on Windows also a stand-in
# gesher-app.ps1 run through the production background process.
param(
    [string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1')
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Set-StrictMode -Version 2
$script:Checks = 0
function Assert-Visit([bool] $value, [string] $message) {
    if (-not $value) { throw "FAIL: $message" }
    $script:Checks++
}

$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput(
    (Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
foreach ($name in 'Write-PanelLog', 'Get-PanelVisitIdentity', 'Send-PanelSettingsShown', 'Send-PanelSettingsClosed',
        'Update-PanelVisitReports', 'Set-PanelVisitRetry', 'Complete-PanelVisitReportsOnExit', 'Clear-PanelSpecialAccessWorkers',
        'Invoke-PanelSpecialAccess', 'Start-PanelSpecialAccess', 'Test-PanelSpecialAccessDone', 'Receive-PanelSpecialAccess') {
    $functions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true))
    if ($functions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($functions[0].Extent.Text))
}
foreach ($variable in '$script:SpecialAccessTimeoutMs', '$script:OrphanSpecialAccessWorkers', '$script:PanelVisitReports',
        '$script:PanelVisitElevationRefused', '$script:PanelVisitTransientStatus', '$script:PanelVisitApprovalRetrySeconds',
        '$script:PanelVisitReportAttempts') {
    $assignments = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq $variable
    }, $true))
    if ($assignments.Count -ne 1) { throw "Expected one production assignment: $variable" }
    . ([scriptblock]::Create($assignments[0].Extent.Text))
}
Assert-Visit ((@($script:PanelVisitElevationRefused) -join ',') -eq '1223,740') 'A declined approval and a refused elevation are the terminal answers'
Assert-Visit ($script:PanelVisitReportAttempts -ge 2 -and $script:PanelVisitReportAttempts -le 8) "Retried failures have a small attempt cap ($script:PanelVisitReportAttempts)"
Assert-Visit ($script:PanelVisitApprovalRetrySeconds -ge 3 -and $script:PanelVisitApprovalRetrySeconds -le 10) "The one more approval prompt waits a few seconds ($script:PanelVisitApprovalRetrySeconds)"
# The protected runtime retries exactly the device statuses the native launcher treats as
# ones a later attempt can get past.
$launcher = [IO.File]::ReadAllText([IO.Path]::GetFullPath(
    (Join-Path (Split-Path -Parent $PanelPath) '../../compat/shell/private_device_launcher.cc')))
if ($launcher -notmatch '(?s)bool TransientDeviceStatus\(DWORD status\) \{(.*?)\n\}') { throw 'TransientDeviceStatus not found' }
$winerror = @{ ERROR_BUSY = 170; ERROR_OPERATION_ABORTED = 995; ERROR_NOT_READY = 21; ERROR_SERVICE_NOT_ACTIVE = 1062 }
$native = @([regex]::Matches($Matches[1], 'ERROR_[A-Z_]+') | ForEach-Object { $winerror[$_.Value] })
Assert-Visit ($native.Count -eq 4 -and $native -notcontains $null -and
    (@($native | Sort-Object) -join ',') -eq (@($script:PanelVisitTransientStatus | Sort-Object) -join ',')) "The retried device statuses mirror TransientDeviceStatus ($($script:PanelVisitTransientStatus -join ','))"

$work = Join-Path ([IO.Path]::GetTempPath()) ('gesher-visit-reports-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$script:PanelLogFile = Join-Path $work 'logs/control-panel.log'
function Get-VisitLog {
    if (-not (Test-Path -LiteralPath $script:PanelLogFile)) { return @() }
    return @([IO.File]::ReadAllLines($script:PanelLogFile))
}
function Reset-VisitLog { Remove-Item -LiteralPath $script:PanelLogFile -Force -ErrorAction SilentlyContinue }
# Lets the next attempt start now, as if its delay had passed.
function Skip-VisitDelay { $script:PanelVisitReports.Peek().RetryAfter = [DateTime]::MinValue }
$identity = (Get-PanelVisitIdentity) -join ' '
$token = '0123456789abcdef0123456789abcdef'

try {
    # The device boundary as a scripted worker: each start answers the next scripted
    # outcome, an exit code or 'timeout' (the production worker's answer for a launcher
    # that did not exit in time).
    & {
        $script:Starts = [Collections.Generic.List[string]]::new()
        $script:Outcomes = [Collections.Generic.Queue[object]]::new()
        $script:StartFails = $false
        function Start-PanelSpecialAccess([string[]] $arguments, [string] $command) {
            if ($script:StartFails) { throw 'no runspace' }
            $script:Starts.Add(($command + ' ' + ($arguments -join ' ')))
            return @{ Outcome = $script:Outcomes.Dequeue() }
        }
        function Test-PanelSpecialAccessDone($worker) { return $true }
        function Receive-PanelSpecialAccess($worker) {
            if ($worker.Outcome -ceq 'timeout') { return [PSCustomObject]@{ ExitCode = -1; Lines = @(); TimedOut = $true } }
            return [PSCustomObject]@{ ExitCode = [int]$worker.Outcome; Lines = @() }
        }
        function Reset-Visit([object[]] $outcomes) {
            $script:PanelVisitReports.Clear(); $script:Starts.Clear(); $script:Outcomes.Clear()
            foreach ($outcome in $outcomes) { $script:Outcomes.Enqueue($outcome) }
            Reset-VisitLog
        }
        # A report that fails with each outcome in turn: every attempt is retried after
        # 1, 2, 4... s, never sooner, and the report is given up after the cap.
        function Test-VisitBackoff([object] $outcome, [string] $label) {
            $cap = $script:PanelVisitReportAttempts
            Reset-Visit @(@($outcome) * $cap)
            Send-PanelSettingsShown @($token)
            Update-PanelVisitReports
            $delays = [Collections.Generic.List[object]]::new()
            for ($attempt = 1; $attempt -le $cap; $attempt++) {
                Assert-Visit ($script:Starts.Count -eq $attempt) "${label}: attempt $attempt started ($($script:Starts.Count))"
                $before = [DateTime]::UtcNow
                Update-PanelVisitReports
                $after = [DateTime]::UtcNow
                if ($attempt -eq $cap) { break }
                $retryAfter = $script:PanelVisitReports.Peek().RetryAfter
                # The delay is measured from inside the update, so it lies between the time
                # left after the update and the time from before it, whatever the runner's speed.
                $delays.Add([double[]]@(($retryAfter - $after).TotalSeconds, ($retryAfter - $before).TotalSeconds))
                for ($tick = 0; $tick -lt 20; $tick++) { Update-PanelVisitReports }
                Assert-Visit ($script:Starts.Count -eq $attempt) "${label}: attempt $attempt is not retried before its delay"
                Skip-VisitDelay
                Update-PanelVisitReports
            }
            Assert-Visit ($script:Starts.Count -eq $cap -and $script:PanelVisitReports.Count -eq 0) "${label}: given up after $cap attempts"
            for ($i = 0; $i -lt $delays.Count; $i++) {
                $expected = [Math]::Pow(2, $i)
                $low = $delays[$i][0]; $high = $delays[$i][1]
                Assert-Visit ($low -lt $expected + 0.5 -and $high -gt $expected - 0.5) "${label}: retry $($i + 1) waits $expected s ($low..$high)"
            }
            $log = @(Get-VisitLog)
            Assert-Visit ($log.Count -eq $cap -and $log[-1] -match "given up after $cap attempts") "${label}: each failure is logged, and the give-up"
        }
        # Protected runtime: a device status a later attempt can get past comes only after an
        # approved prompt, so it is retried once, after the longer delay (another prompt),
        # and the report ends if it comes again: two attempts, never sooner, then dropped.
        function Test-VisitApprovalRetry([object] $outcome, [string] $label) {
            Reset-Visit @($outcome, $outcome, 0)
            Send-PanelSettingsShown @($token)
            Update-PanelVisitReports
            Assert-Visit ($script:Starts.Count -eq 1) "${label}: attempt 1 started"
            $before = [DateTime]::UtcNow
            Update-PanelVisitReports
            $after = [DateTime]::UtcNow
            $retryAfter = $script:PanelVisitReports.Peek().RetryAfter
            $low = ($retryAfter - $after).TotalSeconds
            $high = ($retryAfter - $before).TotalSeconds
            $expected = $script:PanelVisitApprovalRetrySeconds
            Assert-Visit ($low -lt $expected + 0.5 -and $high -gt $expected - 0.5) "${label}: the one retry waits $expected s ($low..$high)"
            for ($tick = 0; $tick -lt 20; $tick++) { Update-PanelVisitReports }
            Assert-Visit ($script:Starts.Count -eq 1) "${label}: not retried before its delay"
            Skip-VisitDelay
            Update-PanelVisitReports
            Assert-Visit ($script:Starts.Count -eq 2) "${label}: attempt 2 started"
            for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
            Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) "${label}: given up after 2 attempts ($($script:Starts.Count))"
            $log = @(Get-VisitLog)
            Assert-Visit ($log.Count -eq 2 -and $log[0] -match "settings-shown: delivery failed \($outcome\); retrying in $script:PanelVisitApprovalRetrySeconds s" -and
                $log[1] -match "settings-shown: delivery failed \($outcome\) after one more approval; not asked again") "${label}: each failure is logged ($($log -join ' | '))"
        }
        # A report whose first attempt ends it: one attempt, one log line matching $pattern,
        # never asked again; the close report behind it is still delivered, once.
        function Test-VisitTerminal([object] $outcome, [string] $pattern, [string] $label) {
            Reset-Visit @($outcome, 0)
            Send-PanelSettingsShown @($token)
            Send-PanelSettingsClosed @($token)
            Clear-PanelSpecialAccessWorkers
            Clear-PanelSpecialAccessWorkers
            Assert-Visit ($script:Starts.Count -eq 1 -and $script:Starts[0] -ceq "settings-shown $identity $token" -and
                $script:PanelVisitReports.Count -eq 1 -and $script:PanelVisitReports.Peek().Command -ceq 'settings-closed') "${label}: ends the shown report after one attempt"
            $log = @(Get-VisitLog)
            Assert-Visit ($log.Count -eq 1 -and $log[0] -match "settings-shown: $pattern; not asked again") "${label}: logged once ($($log -join ' | '))"
            for ($tick = 0; $tick -lt 50; $tick++) { if ($script:PanelVisitReports.Count) { Clear-PanelSpecialAccessWorkers } }
            Assert-Visit ($script:Starts.Count -eq 2 -and $script:Starts[1] -ceq "settings-closed $identity $token" -and
                $script:PanelVisitReports.Count -eq 0) "${label}: the close is still reported, once"
            Assert-Visit (@(Get-VisitLog).Count -eq 1) "${label}: a delivered close logs nothing"

            # The same on the host's exit: no retry, no wait.
            Reset-Visit @($outcome)
            Send-PanelSettingsClosed @($token)
            $watch = [Diagnostics.Stopwatch]::StartNew()
            Complete-PanelVisitReportsOnExit 30000
            Assert-Visit ($script:Starts.Count -eq 1 -and $script:PanelVisitReports.Count -eq 0 -and
                $watch.ElapsedMilliseconds -lt 5000) "${label}: one attempt on closing ($($watch.ElapsedMilliseconds) ms)"
        }

        foreach ($protected in $true, $false) {
            $script:PrivateDesktop = $protected
            $runtime = if ($protected) { 'protected' } else { 'legacy' }

            # A declined approval or a refused elevation ends the report on either runtime.
            foreach ($refused in 1223, 740) {
                Test-VisitTerminal $refused "administrator approval not given \($refused\)" "$runtime exit $refused"
            }

            # Delivered, no device (3) and an older server (4): one attempt, dequeued, no log.
            foreach ($delivered in 0, 3, 4) {
                Reset-Visit @($delivered)
                Send-PanelSettingsShown @($token)
                Update-PanelVisitReports
                Update-PanelVisitReports
                Assert-Visit ($script:Starts.Count -eq 1 -and $script:PanelVisitReports.Count -eq 0 -and
                    @(Get-VisitLog).Count -eq 0) "$runtime exit $delivered completes the report"
            }

            # A device status a later attempt can get past: on the protected runtime one more
            # approval prompt at most; on the legacy runtime growing delays up to the cap.
            foreach ($transient in $script:PanelVisitTransientStatus) {
                if ($protected) { Test-VisitApprovalRetry $transient "$runtime exit $transient" }
                else { Test-VisitBackoff $transient "$runtime exit $transient" }
            }
            # A background worker that returned no result: growing delays on either runtime.
            Test-VisitBackoff -1 "$runtime exit -1"

            # A background worker that cannot be started: retried with the same delays and
            # given up after the cap, without an error reaching the heartbeat.
            Reset-Visit @()
            $script:StartFails = $true
            Send-PanelSettingsShown @($token)
            Update-PanelVisitReports
            Assert-Visit ($script:PanelVisitReports.Count -eq 1 -and
                [Math]::Abs(($script:PanelVisitReports.Peek().RetryAfter - [DateTime]::UtcNow).TotalSeconds - 1) -lt 0.5) "$runtime worker that cannot start waits 1 s"
            for ($tick = 0; $tick -lt 20 -and $script:PanelVisitReports.Count; $tick++) { Skip-VisitDelay; Update-PanelVisitReports }
            $log = @(Get-VisitLog)
            Assert-Visit ($script:PanelVisitReports.Count -eq 0 -and $log.Count -eq $script:PanelVisitReportAttempts -and
                $log[-1] -match 'could not start \(no runspace\); given up after') "$runtime worker that cannot start is given up after the cap"
            $script:StartFails = $false
        }

        # Protected runtime: an approved run that still fails, the "automatically deny
        # elevation requests" policy (ERROR_ACCESS_DENIED), any other exit code, and an
        # approval left unanswered until the worker's timeout are each one attempt.
        $script:PrivateDesktop = $true
        foreach ($failed in 1, 5, 2, 87, 1460) {
            Test-VisitTerminal $failed "delivery failed \($failed\)" "protected exit $failed"
        }
        Test-VisitTerminal 'timeout' "no answer within $([int]($script:SpecialAccessTimeoutMs / 1000)) s" 'protected unanswered approval'
        # A transient status then a declined approval: not asked again.
        Reset-Visit @(170, 1223)
        Send-PanelSettingsShown @($token)
        Update-PanelVisitReports; Update-PanelVisitReports; Skip-VisitDelay; Update-PanelVisitReports; Update-PanelVisitReports
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'protected: a decline after a transient retry ends the report'
        # A transient status then an approved run that fails: not asked again.
        Reset-Visit @(21, 1)
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'protected: a failure after a transient retry ends the report'
        # A transient status that then succeeds is delivered.
        Reset-Visit @(995, 0)
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0 -and
            @(Get-VisitLog).Count -eq 1) 'protected: a transient status is retried once and delivered'
        # Two different transient statuses: the one more approval is used up by the first.
        Reset-Visit @(170, 1062, 0)
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'protected: a second transient status of another kind ends the report'
        # A worker with no result in between does not give a transient status a second retry.
        Reset-Visit @(170, -1, 170, 0)
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 3 -and $script:PanelVisitReports.Count -eq 0) "protected: one approval retry per report, even around a worker with no result ($($script:Starts.Count))"
        # The host's exit with a persistent transient status: one more attempt after the
        # longer delay, then given up, without waiting for the exit timeout.
        Reset-Visit @(@(170) * $script:PanelVisitReportAttempts)
        Send-PanelSettingsClosed @($token)
        $watch = [Diagnostics.Stopwatch]::StartNew()
        Complete-PanelVisitReportsOnExit (($script:PanelVisitApprovalRetrySeconds + 5) * 1000)
        $elapsed = $watch.ElapsedMilliseconds
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0 -and
            $elapsed -ge ($script:PanelVisitApprovalRetrySeconds * 1000 - 500) -and
            $elapsed -lt ($script:PanelVisitApprovalRetrySeconds * 1000 + 3000)) "protected: closing asks once more after $script:PanelVisitApprovalRetrySeconds s, then gives up ($($script:Starts.Count) attempts in $elapsed ms)"

        # Legacy runtime (no approval is asked): other failures, the timeout included, are
        # retried with growing delays as before.
        $script:PrivateDesktop = $false
        foreach ($failed in 1, 5, 'timeout') { Test-VisitBackoff $failed "legacy $failed" }
        Reset-Visit @(1, 0)
        Send-PanelSettingsShown @($token)
        Update-PanelVisitReports; Update-PanelVisitReports; Skip-VisitDelay; Update-PanelVisitReports; Update-PanelVisitReports
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'legacy: a failure is retried until delivered'
        Reset-Visit @(1, 1223)
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Skip-VisitDelay; Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'legacy: a decline after a retry ends the report'
        Reset-Visit @(@(1) * $script:PanelVisitReportAttempts)
        Send-PanelSettingsClosed @($token)
        $watch = [Diagnostics.Stopwatch]::StartNew()
        Complete-PanelVisitReportsOnExit 3500
        Assert-Visit ($script:Starts.Count -le 3) "legacy: closing retries with growing delays ($($script:Starts.Count) attempts in $($watch.ElapsedMilliseconds) ms)"
    }
    $script:PanelVisitReports.Clear()

    # Through the production background process (Windows): a stand-in gesher-app.ps1
    # exits with the scripted code (or hangs, as a launcher waiting on an unanswered
    # approval does) and records each run.
    if ($env:OS -eq 'Windows_NT') {
        $here = $work
        $runs = Join-Path $here 'runs.log'
        $codeFile = Join-Path $here 'exit-code'
        [IO.File]::WriteAllText((Join-Path $here 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)] [string[]] $Arguments = @())
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'runs.log'), ($Arguments -join '|') + [Environment]::NewLine)
$code = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'exit-code')).Trim()
if ($code -ceq 'hang') { Start-Sleep -Seconds 60 }
exit ([int]$code)
'@)
        function Get-Runs { if (Test-Path -LiteralPath $runs) { return @([IO.File]::ReadAllLines($runs)) } return @() }
        function Wait-Visit([int] $count) {
            $watch = [Diagnostics.Stopwatch]::StartNew()
            while ($watch.ElapsedMilliseconds -lt 60000) {
                Clear-PanelSpecialAccessWorkers
                $report = if ($script:PanelVisitReports.Count) { $script:PanelVisitReports.Peek() } else { $null }
                if (-not $report -or (@(Get-Runs).Count -ge $count -and -not $report.Worker)) { return }
                Start-Sleep -Milliseconds 50
            }
            throw 'FAIL: the background delivery did not finish'
        }
        # Protected runtime: a declined approval, a refused elevation, an approved run that
        # still fails and an approval left unanswered are each one run.
        $script:PrivateDesktop = $true
        $script:SpecialAccessTimeoutMs = 1500
        foreach ($outcome in '1223', '740', '1', 'hang') {
            Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
            [IO.File]::WriteAllText($codeFile, $outcome)
            Send-PanelSettingsShown @($token)
            Wait-Visit 1
            Start-Sleep -Milliseconds 1500
            for ($tick = 0; $tick -lt 10; $tick++) { if ($script:PanelVisitReports.Count) { Clear-PanelSpecialAccessWorkers }; Start-Sleep -Milliseconds 100 }
            $all = @(Get-Runs)
            Assert-Visit ($all.Count -eq 1 -and $all[0] -ceq ("settings-shown|" + ($identity -replace ' ', '|') + "|$token") -and
                $script:PanelVisitReports.Count -eq 0) "Protected $outcome through gesher-app.ps1 is one run ($($all.Count))"
        }
        $script:SpecialAccessTimeoutMs = 120000
        Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
        [IO.File]::WriteAllText($codeFile, '0')
        Send-PanelSettingsClosed @($token)
        Wait-Visit 1
        Assert-Visit (@(Get-Runs).Count -eq 1 -and $script:PanelVisitReports.Count -eq 0) 'A delivered report through gesher-app.ps1 is one run'
        # A transient device status through gesher-app.ps1 is retried once (protected), and
        # on the legacy runtime any failure is retried up to the cap.
        foreach ($case in @(@($true, '170', 2), @($false, '1', $script:PanelVisitReportAttempts))) {
            $script:PrivateDesktop = $case[0]
            Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
            [IO.File]::WriteAllText($codeFile, $case[1])
            Send-PanelSettingsShown @($token)
            for ($attempt = 1; $attempt -le $script:PanelVisitReportAttempts -and $script:PanelVisitReports.Count; $attempt++) {
                Wait-Visit $attempt
                if ($script:PanelVisitReports.Count) { Skip-VisitDelay }
            }
            for ($tick = 0; $tick -lt 20 -and $script:PanelVisitReports.Count; $tick++) { Clear-PanelSpecialAccessWorkers; Start-Sleep -Milliseconds 100 }
            Assert-Visit (@(Get-Runs).Count -eq $case[2] -and $script:PanelVisitReports.Count -eq 0) "Exit $($case[1]) (protected: $($case[0])) through gesher-app.ps1 runs $($case[2]) times, then is given up ($(@(Get-Runs).Count))"
        }
    } else {
        Write-Host 'SKIP: the stand-in gesher-app.ps1 through the background process requires Windows PowerShell.'
    }
} finally {
    Start-Sleep -Milliseconds 200
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "PASS: control panel Settings visit report retries ($script:Checks checks)"
