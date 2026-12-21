# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center log (logs\control-panel.log) and the diagnostics helper (open or export logs).
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# A diagnostic line in logs\control-panel.log; never fails the caller.
function Write-PanelLog([string] $message) {
    try {
        $directory = Split-Path -Parent $script:PanelLogFile
        if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
        [IO.File]::AppendAllText($script:PanelLogFile,
            "$([DateTime]::Now.ToString('yyyy-MM-dd HH:mm:ss')) $message`r`n", [Text.UTF8Encoding]::new($false))
    } catch { }
}

# A startup timing line: "startup: <milestone> at <N> ms", N counted from the start of
# gesher-control-panel.ps1 ($script:PanelStartup), or the given milliseconds. Only names
# and numbers: no paths, user or app data. Never fails the caller.
function Write-PanelStartupTiming([string] $milestone, $milliseconds = $null, [string] $detail = '') {
    try {
        if (-not $script:PanelStartup) { return }
        if ($null -eq $milliseconds) { $milliseconds = $script:PanelStartup.Clock.ElapsedMilliseconds }
        $line = "startup: $milestone at $([long]$milliseconds) ms"
        if ($detail) { $line += " ($detail)" }
        Write-PanelLog $line
    } catch { }
}

# The native helper's startup line: "helper ready", or "helper failed" with only the
# exception's type name (its message may hold a path). Never fails the caller.
function Write-PanelHelperTiming {
    try {
        if (-not $script:PanelStartup) { return }
        $details = @()
        if ($script:PanelStartup.HelperError) { $details += [string]$script:PanelStartup.HelperError }
        if ($null -ne $script:PanelStartup.ProcessMs) { $details += "process started $($script:PanelStartup.ProcessMs) ms before the script" }
        $milestone = if ($script:PanelStartup.HelperError) { 'helper failed' } else { 'helper ready' }
        Write-PanelStartupTiming $milestone $script:PanelStartup.HelperMs ($details -join '; ')
    } catch { }
}

# Run collection outside the dispatcher so UAC and large logs do not freeze
# heartbeat/close processing in the Control Center.
function Start-PanelDiagnostics([string] $Action) {
    $helper = Join-Path $here 'gesher-diagnostics.ps1'
    $env:GESHER_PANEL_UI_LANGUAGE = $script:GesherUiLanguage
    # Encode literal PowerShell arguments, including a drive-root profile's
    # trailing slash. Always use the installed Windows PowerShell WPF host,
    # even if the panel itself was launched from PowerShell 7.
    $command = "& '" + $helper.Replace("'", "''") + "' -Action '" + $Action +
        "' -ProfileRoot '" + $root.Replace("'", "''") + "'"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($command))
    $hostPath = Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell\v1.0\powershell.exe'
    Start-Process -FilePath $hostPath -WindowStyle Hidden -ArgumentList @(
        '-NoProfile', '-STA', '-ExecutionPolicy', 'Bypass', '-EncodedCommand', $encoded)
}
