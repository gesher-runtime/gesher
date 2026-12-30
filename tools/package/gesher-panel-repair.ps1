# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Repair permissions: offered after the device fails to start with
# ERROR_ACCESS_DENIED. Opening Gesher's protected data folder in File Explorer
# and choosing Continue makes Windows add a full-control permission for the
# desktop user, which the protected runtime correctly refuses. On the user's
# confirmation and administrator approval, the installed
# gesher-repair-protected-permissions.ps1 -FromStartupRecord reads the broker's
# startup record (only administrators can read it) and removes that one
# permission from the directory the record names (for the broker's
# installation-state directories, from each directory of the desktop user's
# installation-state chain that carries it, and its inherited copy from the
# files directly in those directories; for the desktop user's profile roots,
# from each one that carries it; for the logs folders in them, from each one
# that carries it, and its inherited copy from the log files directly in
# them), or changes nothing. It never
# resets permissions recursively and the runtime's own check stays unchanged.
# Dot-sourced by gesher-control-panel.ps1 (its dialogs) and by the action
# worker for the elevated run (Invoke-PanelPermissionRepair).

# The helper's exit codes, and ERROR_CANCELLED when the administrator prompt
# was declined. Any other code is an unfinished repair.
$script:PanelPermissionRepairTexts = @{
    0 = 'cp_permission_repair_done'
    10 = 'cp_permission_repair_not_applicable'
    11 = 'cp_permission_repair_refused'
    12 = 'cp_permission_repair_refused_location'
    13 = 'cp_permission_repair_record_unavailable'
    1223 = 'cp_permission_repair_cancelled'
}

# A local or Microsoft Entra ID user: the accounts the broker names a desktop
# user's protected directory after.
function Test-PanelDesktopSid([AllowNull()][string] $Sid) {
    return [bool]($Sid -cmatch '\AS-1-(?:5-21|12-1)-(?:[0-9]+-){3}[0-9]+\z')
}

# The desktop user running the Control Center, read before elevation: an
# administrator who approves the prompt from another account must not have the
# helper look for that administrator's own permission instead.
function Get-PanelDesktopSid {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try { $sid = [string]$identity.User.Value } finally { $identity.Dispose() }
    if (-not (Test-PanelDesktopSid $sid)) { throw 'This Windows account is not a desktop user account.' }
    return $sid
}

# One command line for powershell.exe: only the validated SID and the installed
# helper's path, which Windows never allows to contain a double quote.
function Get-PanelPermissionRepairArguments([string] $Script, [string] $Sid) {
    if (-not (Test-PanelDesktopSid $Sid)) { throw 'Not a desktop user SID.' }
    if ([string]::IsNullOrEmpty($Script) -or -not [IO.Path]::IsPathRooted($Script) -or $Script.Contains('"')) {
        throw 'Invalid repair helper path.'
    }
    return '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $Script + '" -DesktopSid ' + $Sid + ' -FromStartupRecord'
}

# The Control Center window's handle, passed to the worker as a number: the
# worker has no window, so without it the administrator prompt may only flash
# in the taskbar. 0 when the window has none (yet); the prompt then still opens.
function Get-PanelWindowHandle {
    try {
        if ($null -eq $window) { return [int64]0 }
        return [int64][System.Windows.Interop.WindowInteropHelper]::new($window).Handle
    } catch { return [int64]0 }
}

# The elevated start of the helper. ShellExecuteEx receives the owner window
# only when ErrorDialog is set (.NET passes ErrorDialogParentHandle as its hwnd
# only then), and the administrator prompt then comes to the front over it.
function New-PanelPermissionRepairStartInfo([string] $Script, [string] $Sid, [int64] $WindowHandle = 0) {
    $start = [Diagnostics.ProcessStartInfo]::new([IO.Path]::Combine([Environment]::GetFolderPath('System'), 'WindowsPowerShell\v1.0\powershell.exe'))
    $start.Arguments = Get-PanelPermissionRepairArguments $Script $Sid
    $start.UseShellExecute = $true
    $start.Verb = 'runas'
    $start.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    if ($WindowHandle -ne 0) {
        $start.ErrorDialog = $true
        $start.ErrorDialogParentHandle = [IntPtr]$WindowHandle
    }
    return $start
}

# Runs the helper elevated and waits for it: its exit code, or 1223 when the
# administrator prompt was declined. ShellExecute reports that as a
# Win32Exception, which Start-Process would replace with a generic error.
function Invoke-PanelPermissionRepair([string] $Here, [string] $Sid, [int64] $WindowHandle = 0) {
    $script = Join-Path $Here 'gesher-repair-protected-permissions.ps1'
    if (-not [IO.File]::Exists($script)) { return 2 }
    $start = New-PanelPermissionRepairStartInfo $script $Sid $WindowHandle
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

function Get-PanelPermissionRepairMessage([int] $Code) {
    $key = $script:PanelPermissionRepairTexts[$Code]
    if ($key) { return Get-GesherText $key }
    return Get-GesherText 'cp_permission_repair_failed' @($Code)
}

# From the failure dialog's Repair permissions button: explain, then run.
function Start-PanelPermissionRepair {
    $sid = $null
    try { $sid = Get-PanelDesktopSid }
    catch {
        Show-ModernMessageDialog -Title (Get-GesherText 'cp_permission_repair_title') -Message (Get-GesherText 'cp_permission_repair_unavailable') -IsError $true
        return $false
    }
    $confirmed = Show-ModernConfirmDialog -Title (Get-GesherText 'cp_permission_repair_title') `
        -Message (Get-GesherText 'cp_permission_repair_confirm') -Detail (Get-GesherText 'cp_permission_repair_confirm_detail') `
        -ConfirmText (Get-GesherText 'cp_permission_repair_confirm_button') -CancelText (Get-GesherText 'cp_update_cancel') -IsWarning
    if (-not $confirmed) { return $false }
    return (Start-PanelAction 'PermissionRepair' @{ DesktopSid = $sid; WindowHandle = (Get-PanelWindowHandle) } (Get-GesherText 'cp_permission_repair_running'))
}

# After the elevated helper: its outcome, and after a repair the offer to start
# the device again (never started without the user's answer).
function Show-PanelPermissionRepairResult([int] $Code) {
    $title = Get-GesherText 'cp_permission_repair_title'
    $message = Get-PanelPermissionRepairMessage $Code
    if ($Code -eq 0) {
        $start = Show-ModernConfirmDialog -Title $title -Message $message `
            -ConfirmText (Get-GesherText 'cp_btn_start') -CancelText (Get-GesherText 'cp_permission_repair_later')
        if ($start) { return (Start-PanelAction 'Device' @{ Command = 'start' }) }
        return $false
    }
    Show-ModernMessageDialog -Title $title -Message $message -IsError ($Code -ne 1223)
    return $false
}
