# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Install protected runtime: offered on the home screen of a portable Gesher
# whose device status says that the protected runtime's service does not exist
# on this PC (ERROR_SERVICE_DOES_NOT_EXIST, 1060; issue #947). Extracting the
# portable package or updating it never installs anything on the PC, so the
# runtime is installed only when the user presses the button: the runtime's own
# Setup beside gesher-app.exe (protected-runtime-setup.exe) runs elevated, with
# the arguments the standard Setup gives it (gesher.iss), after the user
# approves Windows' administrator prompt. A standard installation is not
# offered the button: its Setup installs the runtime itself and fails when it
# could not, and running Setup again repairs it. Dot-sourced by
# gesher-control-panel.ps1 (its card and dialogs) and by the action worker for
# the elevated run (Invoke-PanelProtectedRuntimeSetup), after
# gesher-panel-repair.ps1, whose window handle rule it shares.

$script:PanelProtectedRuntimeSetupName = 'protected-runtime-setup.exe'
# The runtime Setup's exit codes, and ERROR_CANCELLED when the administrator
# prompt was declined. Any other code is an installation that did not complete.
$script:PanelProtectedRuntimeSetupTexts = @{
    0 = 'cp_protected_runtime_setup_done'
    1223 = 'cp_protected_runtime_setup_cancelled'
}
# The runtime Setup's own reason when the all-users WebView2 Runtime is missing
# (PrepareToInstall in gesher-usb-broker.iss), as it writes it to its log.
$script:PanelProtectedRuntimeWebView2Reason = 'Install Microsoft Edge WebView2 Runtime for all users before installing the protected Android runtime.'

# The button is offered only when all of these hold: the device's status said
# that the protected runtime is not installed (Get-PrivateDeviceStatus sets
# $script:ProtectedRuntimeMissing), this Control Center runs from a
# portable runtime directory, and the runtime's Setup is beside its files.
function Test-PanelProtectedRuntimeSetupOffered([string] $Here, [bool] $Missing) {
    if (-not $Missing -or [string]::IsNullOrEmpty($Here)) { return $false }
    if (-not (Get-GesherPortableRoot $Here)) { return $false }
    return [IO.File]::Exists((Join-Path $Here $script:PanelProtectedRuntimeSetupName))
}

# Where the runtime Setup writes its log: the profile's logs folder, which a
# diagnostics export collects.
function Get-PanelProtectedRuntimeSetupLog([string] $ProfileRoot) {
    return Join-Path (Join-Path $ProfileRoot 'logs') 'protected-runtime-setup.log'
}

# The standard Setup's arguments for the runtime Setup (gesher.iss): silent,
# no message boxes, no restart, and its log. Windows never allows a double
# quote in a path, so a quote means the path is not one.
function Get-PanelProtectedRuntimeSetupArguments([string] $Log) {
    if ([string]::IsNullOrEmpty($Log) -or -not [IO.Path]::IsPathRooted($Log) -or $Log.Contains('"')) {
        throw 'Invalid protected runtime Setup log path.'
    }
    return '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG="' + $Log + '"'
}

# The elevated start, owned by the Control Center window when its handle is
# known, exactly as New-PanelPermissionRepairStartInfo.
function New-PanelProtectedRuntimeSetupStartInfo([string] $Setup, [string] $Log, [int64] $WindowHandle = 0) {
    if ([string]::IsNullOrEmpty($Setup) -or -not [IO.Path]::IsPathRooted($Setup)) { throw 'Invalid protected runtime Setup path.' }
    $start = [Diagnostics.ProcessStartInfo]::new($Setup)
    $start.Arguments = Get-PanelProtectedRuntimeSetupArguments $Log
    $start.WorkingDirectory = [IO.Path]::GetDirectoryName($Setup)
    $start.UseShellExecute = $true
    $start.Verb = 'runas'
    $start.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    if ($WindowHandle -ne 0) {
        $start.ErrorDialog = $true
        $start.ErrorDialogParentHandle = [IntPtr]$WindowHandle
    }
    return $start
}

# Runs the runtime Setup elevated and waits for it: its exit code, 1223 when the
# administrator prompt was declined, 2 when no runtime Setup is beside the
# runtime files. ShellExecute reports a declined prompt as a Win32Exception,
# which Start-Process would replace with a generic error.
function Invoke-PanelProtectedRuntimeSetup([string] $Here, [string] $Log, [int64] $WindowHandle = 0) {
    $setup = Join-Path $Here $script:PanelProtectedRuntimeSetupName
    if (-not [IO.File]::Exists($setup)) { return 2 }
    $start = New-PanelProtectedRuntimeSetupStartInfo $setup $Log $WindowHandle
    # The log's folder exists before the elevated Setup writes to it.
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Log))
    # An earlier run's log must not give its reason to a run that fails before
    # the Setup writes its own log.
    try { [IO.File]::Delete($Log) } catch { }
    try { $process = [Diagnostics.Process]::Start($start) }
    catch {
        $cause = $_.Exception
        while ($null -ne $cause.InnerException) { $cause = $cause.InnerException }
        if ($cause -is [ComponentModel.Win32Exception] -and $cause.NativeErrorCode -eq 1223) { return 1223 }
        throw
    }
    if ($null -eq $process) { return 1 }
    try { $process.WaitForExit(); return [int]$process.ExitCode } finally { $process.Dispose() }
}

# True when the runtime Setup's log gives the missing all-users WebView2
# Runtime as its reason. Reads at most the log's last 1 MiB.
function Test-PanelProtectedRuntimeSetupNeedsWebView2([string] $Log) {
    try {
        $stream = [IO.File]::Open($Log, 'Open', 'Read', 'ReadWrite, Delete')
        try {
            $length = [Math]::Min($stream.Length, 1048576)
            [void]$stream.Seek(-$length, 'End')
            $bytes = New-Object byte[] $length
            $read = 0
            while ($read -lt $length) {
                $count = $stream.Read($bytes, $read, $length - $read)
                if ($count -eq 0) { break }
                $read += $count
            }
        } finally { $stream.Dispose() }
        return [Text.Encoding]::UTF8.GetString($bytes, 0, $read).Contains($script:PanelProtectedRuntimeWebView2Reason)
    } catch { return $false }
}

function Get-PanelProtectedRuntimeSetupMessage([int] $Code, [bool] $NeedsWebView2 = $false) {
    $key = $script:PanelProtectedRuntimeSetupTexts[$Code]
    if ($key) { return Get-GesherText $key }
    if ($NeedsWebView2) { return Get-GesherText 'cp_protected_runtime_setup_webview2' }
    return Get-GesherText 'cp_protected_runtime_setup_failed' @($Code)
}

# Shows the card while the button is offered (Refresh-Dashboard).
function Update-ProtectedRuntimeView {
    $view = $script:ProtectedRuntimeView
    if (-not $view -or -not $view.Card) { return }
    $visibility = if (Test-PanelProtectedRuntimeSetupOffered $here ([bool]$script:ProtectedRuntimeMissing)) { 'Visible' } else { 'Collapsed' }
    if ([string]$view.Card.Visibility -cne $visibility) { $view.Card.Visibility = $visibility }
}

# From the card's button, and only from it: the runtime Setup runs as a panel
# action, which disables the button while it runs.
function Start-PanelProtectedRuntimeSetup {
    if (-not (Test-PanelProtectedRuntimeSetupOffered $here ([bool]$script:ProtectedRuntimeMissing))) { return $false }
    return (Start-PanelAction 'ProtectedRuntimeSetup' @{ Log = (Get-PanelProtectedRuntimeSetupLog $root); WindowHandle = (Get-PanelWindowHandle) } (Get-GesherText 'cp_protected_runtime_setup_running'))
}

# After the runtime Setup: once installed, the offer to start the device (never
# started without the user's answer). A declined administrator prompt is only
# said in the status line; any other code is an error with its code.
function Show-PanelProtectedRuntimeSetupResult([int] $Code, [string] $Log) {
    $title = Get-GesherText 'cp_protected_runtime_setup_title'
    if ($Code -eq 0) {
        $start = Show-ModernConfirmDialog -Title $title -Message (Get-PanelProtectedRuntimeSetupMessage 0) `
            -ConfirmText (Get-GesherText 'cp_btn_start') -CancelText (Get-GesherText 'cp_permission_repair_later')
        if ($start) { return (Start-PanelAction 'Device' @{ Command = 'start' }) }
        return $false
    }
    if ($Code -eq 1223) {
        $statusMessage.Text = Get-PanelProtectedRuntimeSetupMessage 1223
        return $false
    }
    $needsWebView2 = $Log -and (Test-PanelProtectedRuntimeSetupNeedsWebView2 $Log)
    Show-ModernMessageDialog -Title $title -Message (Get-PanelProtectedRuntimeSetupMessage $Code $needsWebView2) -IsError $true
    return $false
}
