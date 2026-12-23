# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's Settings visit reports (settings-shown / settings-closed, ADR 0087)
# when their delivery fails. On the protected runtime each delivery runs gesher-app, which
# asks Windows for administrator approval: a declined approval (ERROR_CANCELLED, 1223) or
# one Windows could not give (ERROR_ELEVATION_REQUIRED, 740) ends that report at once,
# and every other failure is retried a bounded number of times with growing delays, so no
# failure asks again every second. Runs the production functions; the device boundary is
# a scripted worker everywhere, and on Windows also a stand-in gesher-app.ps1 run through
# the production background process.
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
        'Update-PanelVisitReports', 'Complete-PanelVisitReportsOnExit', 'Clear-PanelSpecialAccessWorkers',
        'Invoke-PanelSpecialAccess', 'Start-PanelSpecialAccess', 'Test-PanelSpecialAccessDone', 'Receive-PanelSpecialAccess') {
    $functions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true))
    if ($functions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($functions[0].Extent.Text))
}
foreach ($variable in '$script:SpecialAccessTimeoutMs', '$script:OrphanSpecialAccessWorkers', '$script:PanelVisitReports',
        '$script:PanelVisitElevationRefused', '$script:PanelVisitReportAttempts', '$script:PanelVisitRetryMaxSeconds') {
    $assignments = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq $variable
    }, $true))
    if ($assignments.Count -ne 1) { throw "Expected one production assignment: $variable" }
    . ([scriptblock]::Create($assignments[0].Extent.Text))
}
Assert-Visit ((@($script:PanelVisitElevationRefused) -join ',') -eq '1223,740') 'A declined approval and a refused elevation are the terminal answers'
Assert-Visit ($script:PanelVisitReportAttempts -ge 2 -and $script:PanelVisitReportAttempts -le 8) "Other failures have a small attempt cap ($script:PanelVisitReportAttempts)"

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
    # The device boundary as a scripted worker: each start answers the next exit code.
    & {
        $script:Starts = [Collections.Generic.List[string]]::new()
        $script:ExitCodes = [Collections.Generic.Queue[int]]::new()
        $script:StartFails = $false
        function Start-PanelSpecialAccess([string[]] $arguments, [string] $command) {
            if ($script:StartFails) { throw 'no runspace' }
            $script:Starts.Add(($command + ' ' + ($arguments -join ' ')))
            return @{ ExitCode = $script:ExitCodes.Dequeue() }
        }
        function Test-PanelSpecialAccessDone($worker) { return $true }
        function Receive-PanelSpecialAccess($worker) { return [PSCustomObject]@{ ExitCode = $worker.ExitCode; Lines = @() } }
        function Reset-Visit([int[]] $codes) {
            $script:PanelVisitReports.Clear(); $script:Starts.Clear(); $script:ExitCodes.Clear()
            foreach ($code in $codes) { $script:ExitCodes.Enqueue($code) }
            Reset-VisitLog
        }

        # A declined approval or a refused elevation: one attempt, dequeued, one log line,
        # and the heartbeat never asks for that report again. The next report still runs.
        foreach ($refused in 1223, 740) {
            Reset-Visit @($refused, 0)
            Send-PanelSettingsShown @($token)
            Send-PanelSettingsClosed @($token)
            Clear-PanelSpecialAccessWorkers
            Clear-PanelSpecialAccessWorkers
            Assert-Visit ($script:Starts.Count -eq 1 -and $script:Starts[0] -ceq "settings-shown $identity $token" -and
                $script:PanelVisitReports.Count -eq 1 -and $script:PanelVisitReports.Peek().Command -ceq 'settings-closed') "Exit $refused ends the shown report after one attempt"
            $log = @(Get-VisitLog)
            Assert-Visit ($log.Count -eq 1 -and $log[0] -match "settings-shown: administrator approval not given \($refused\); not asked again") "Exit $refused is logged once"
            for ($tick = 0; $tick -lt 50; $tick++) { if ($script:PanelVisitReports.Count) { Clear-PanelSpecialAccessWorkers } }
            Assert-Visit ($script:Starts.Count -eq 2 -and $script:Starts[1] -ceq "settings-closed $identity $token" -and
                $script:PanelVisitReports.Count -eq 0) "After exit $refused the close is still reported, once"
            Assert-Visit (@(Get-VisitLog).Count -eq 1) "A delivered close after exit $refused logs nothing"

            # The same on the host's exit: no retry, no wait.
            Reset-Visit @($refused)
            Send-PanelSettingsClosed @($token)
            $watch = [Diagnostics.Stopwatch]::StartNew()
            Complete-PanelVisitReportsOnExit 30000
            Assert-Visit ($script:Starts.Count -eq 1 -and $script:PanelVisitReports.Count -eq 0 -and
                $watch.ElapsedMilliseconds -lt 5000) "Exit $refused on closing is one attempt ($($watch.ElapsedMilliseconds) ms)"
        }

        # Delivered, no device (3) and an older server (4): one attempt, dequeued, no log.
        foreach ($delivered in 0, 3, 4) {
            Reset-Visit @($delivered)
            Send-PanelSettingsShown @($token)
            Update-PanelVisitReports
            Update-PanelVisitReports
            Assert-Visit ($script:Starts.Count -eq 1 -and $script:PanelVisitReports.Count -eq 0 -and
                @(Get-VisitLog).Count -eq 0) "Exit $delivered completes the report"
        }

        # Any other failure, including an approved elevation whose run still fails: retried
        # with growing delays, never sooner, and given up after the cap.
        $cap = $script:PanelVisitReportAttempts
        Reset-Visit @(@(1) * $cap)
        Send-PanelSettingsShown @($token)
        Update-PanelVisitReports
        $delays = [Collections.Generic.List[double]]::new()
        for ($attempt = 1; $attempt -le $cap; $attempt++) {
            Assert-Visit ($script:Starts.Count -eq $attempt) "Attempt $attempt started ($($script:Starts.Count))"
            $before = [DateTime]::UtcNow
            Update-PanelVisitReports
            if ($attempt -eq $cap) { break }
            $delays.Add(($script:PanelVisitReports.Peek().RetryAfter - $before).TotalSeconds)
            for ($tick = 0; $tick -lt 20; $tick++) { Update-PanelVisitReports }
            Assert-Visit ($script:Starts.Count -eq $attempt) "Attempt $attempt is not retried before its delay"
            Skip-VisitDelay
            Update-PanelVisitReports
        }
        Assert-Visit ($script:Starts.Count -eq $cap -and $script:PanelVisitReports.Count -eq 0) "A failing report is given up after $cap attempts"
        for ($i = 0; $i -lt $delays.Count; $i++) {
            $expected = [Math]::Min($script:PanelVisitRetryMaxSeconds, [Math]::Pow(2, $i))
            Assert-Visit ([Math]::Abs($delays[$i] - $expected) -lt 0.5) "Retry $($i + 1) waits $expected s ($($delays[$i]))"
            if ($i) { Assert-Visit ($delays[$i] -gt $delays[$i - 1]) "Retry $($i + 1) waits longer than the one before" }
        }
        $log = @(Get-VisitLog)
        Assert-Visit ($log.Count -eq $cap -and $log[-1] -match "given up after $cap attempts") 'Each failure is logged, and the give-up'

        # A transient failure that then succeeds is delivered.
        Reset-Visit @(1, 0)
        Send-PanelSettingsShown @($token)
        Update-PanelVisitReports; Update-PanelVisitReports; Skip-VisitDelay; Update-PanelVisitReports; Update-PanelVisitReports
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'A transient failure is retried until delivered'

        # A transient failure then a declined approval: not asked again.
        Reset-Visit @(-1, 1223)
        Send-PanelSettingsShown @($token)
        Update-PanelVisitReports; Update-PanelVisitReports; Skip-VisitDelay; Update-PanelVisitReports; Update-PanelVisitReports
        for ($tick = 0; $tick -lt 20; $tick++) { if ($script:PanelVisitReports.Count) { Update-PanelVisitReports } }
        Assert-Visit ($script:Starts.Count -eq 2 -and $script:PanelVisitReports.Count -eq 0) 'A decline after a retry ends the report'

        # The host's exit with a persistent failure: a few attempts, not one a second.
        Reset-Visit @(@(1) * $cap)
        Send-PanelSettingsClosed @($token)
        $watch = [Diagnostics.Stopwatch]::StartNew()
        Complete-PanelVisitReportsOnExit 3500
        Assert-Visit ($script:Starts.Count -le 3) "Closing retries with growing delays ($($script:Starts.Count) attempts in $($watch.ElapsedMilliseconds) ms)"

        # A worker that cannot be started is bounded too.
        Reset-Visit @()
        $script:StartFails = $true
        Send-PanelSettingsShown @($token)
        for ($tick = 0; $tick -lt 20 -and $script:PanelVisitReports.Count; $tick++) {
            try { Update-PanelVisitReports } catch { }
        }
        Assert-Visit ($script:PanelVisitReports.Count -eq 0) 'A report whose worker cannot start is given up'
        $script:StartFails = $false
    }
    $script:PanelVisitReports.Clear()

    # Through the production background process (Windows): a stand-in gesher-app.ps1
    # exits with the scripted code and records each run.
    if ($env:OS -eq 'Windows_NT') {
        $here = $work
        $runs = Join-Path $here 'runs.log'
        $codeFile = Join-Path $here 'exit-code'
        [IO.File]::WriteAllText((Join-Path $here 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)] [string[]] $Arguments = @())
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'runs.log'), ($Arguments -join '|') + [Environment]::NewLine)
exit ([int]([IO.File]::ReadAllText((Join-Path $PSScriptRoot 'exit-code')).Trim()))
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
        foreach ($refused in 1223, 740) {
            Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
            [IO.File]::WriteAllText($codeFile, "$refused")
            Send-PanelSettingsShown @($token)
            Wait-Visit 1
            Start-Sleep -Milliseconds 1500
            for ($tick = 0; $tick -lt 10; $tick++) { if ($script:PanelVisitReports.Count) { Clear-PanelSpecialAccessWorkers }; Start-Sleep -Milliseconds 100 }
            $all = @(Get-Runs)
            Assert-Visit ($all.Count -eq 1 -and $all[0] -ceq ("settings-shown|" + ($identity -replace ' ', '|') + "|$token") -and
                $script:PanelVisitReports.Count -eq 0) "Exit $refused through gesher-app.ps1 is one run ($($all.Count))"
        }
        Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
        [IO.File]::WriteAllText($codeFile, '0')
        Send-PanelSettingsClosed @($token)
        Wait-Visit 1
        Assert-Visit (@(Get-Runs).Count -eq 1 -and $script:PanelVisitReports.Count -eq 0) 'A delivered report through gesher-app.ps1 is one run'
        Remove-Item -LiteralPath $runs -Force -ErrorAction SilentlyContinue
        [IO.File]::WriteAllText($codeFile, '1')
        Send-PanelSettingsShown @($token)
        for ($attempt = 1; $attempt -le $script:PanelVisitReportAttempts -and $script:PanelVisitReports.Count; $attempt++) {
            Wait-Visit $attempt
            if ($script:PanelVisitReports.Count) { Skip-VisitDelay }
        }
        for ($tick = 0; $tick -lt 20 -and $script:PanelVisitReports.Count; $tick++) { Clear-PanelSpecialAccessWorkers; Start-Sleep -Milliseconds 100 }
        Assert-Visit (@(Get-Runs).Count -eq $script:PanelVisitReportAttempts -and $script:PanelVisitReports.Count -eq 0) "A failing gesher-app.ps1 runs $($script:PanelVisitReportAttempts) times, then is given up ($(@(Get-Runs).Count))"
    } else {
        Write-Host 'SKIP: the stand-in gesher-app.ps1 through the background process requires Windows PowerShell.'
    }
} finally {
    Start-Sleep -Milliseconds 200
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "PASS: control panel Settings visit report retries ($script:Checks checks)"
