# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Choose data: offered after the device fails to start with
# ERROR_ALREADY_EXISTS. A first protected start that finds the old desktop data
# folder with files in it and a protected data folder that already holds data,
# without a migration journal, changes neither and stops at
# data.private-migration.target-conflict (ADR 0101). The user chooses which
# copy to keep: the current protected data, or the older desktop data, imported
# as on a first start. On administrator approval, the installed
# gesher-resolve-data-conflict.ps1 -FromStartupRecord reads the broker's startup
# record (only administrators can read it) and moves the folder that is not
# used, whole, or changes nothing: the older data into a backup folder in the
# user's own Gesher folder, the protected data into a recovery folder only
# administrators can list. Nothing is deleted. Dot-sourced by gesher-control-panel.ps1 (its
# dialogs) and by the action worker for the elevated run
# (Invoke-PanelDataConflict), after gesher-panel-repair.ps1, whose desktop SID,
# window handle and elevated start rules it shares.

# The helper's exit codes, and ERROR_CANCELLED when the administrator prompt
# was declined. Any other code is an unfinished move.
$script:PanelDataConflictTexts = @{
    0 = 'cp_data_conflict_done'
    10 = 'cp_data_conflict_not_applicable'
    11 = 'cp_data_conflict_refused'
    12 = 'cp_data_conflict_refused_location'
    13 = 'cp_data_conflict_record_unavailable'
    14 = 'cp_data_conflict_in_use'
    1223 = 'cp_data_conflict_cancelled'
}
# The user's two answers, as the helper's -Choice names them.
$script:PanelDataConflictChoices = @('KeepProtected', 'ImportLegacy')

# One command line for powershell.exe: only the validated SID, one of the two
# fixed choices and the installed helper's path, which Windows never allows to
# contain a double quote.
function Get-PanelDataConflictArguments([string] $Script, [string] $Sid, [string] $Choice) {
    if (-not (Test-PanelDesktopSid $Sid)) { throw 'Not a desktop user SID.' }
    if ($script:PanelDataConflictChoices -cnotcontains $Choice) { throw 'Not a data choice.' }
    if ([string]::IsNullOrEmpty($Script) -or -not [IO.Path]::IsPathRooted($Script) -or $Script.Contains('"')) {
        throw 'Invalid data conflict helper path.'
    }
    return '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $Script + '" -DesktopSid ' + $Sid + ' -Choice ' + $Choice + ' -FromStartupRecord'
}

# The elevated start, owned by the Control Center window when its handle is
# known, exactly as New-PanelPermissionRepairStartInfo.
function New-PanelDataConflictStartInfo([string] $Script, [string] $Sid, [string] $Choice, [int64] $WindowHandle = 0) {
    $start = [Diagnostics.ProcessStartInfo]::new([IO.Path]::Combine([Environment]::GetFolderPath('System'), 'WindowsPowerShell\v1.0\powershell.exe'))
    $start.Arguments = Get-PanelDataConflictArguments $Script $Sid $Choice
    $start.UseShellExecute = $true
    $start.Verb = 'runas'
    $start.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    if ($WindowHandle -ne 0) {
        $start.ErrorDialog = $true
        $start.ErrorDialogParentHandle = [IntPtr]$WindowHandle
    }
    return $start
}

# Runs the helper elevated and waits for it: its exit code, 1223 when the
# administrator prompt was declined, 2 when no helper is installed.
function Invoke-PanelDataConflict([string] $Here, [string] $Sid, [string] $Choice, [int64] $WindowHandle = 0) {
    $script = Join-Path $Here 'gesher-resolve-data-conflict.ps1'
    if (-not [IO.File]::Exists($script)) { return 2 }
    $start = New-PanelDataConflictStartInfo $script $Sid $Choice $WindowHandle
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

# A completed move names where the folder that is not used went, which differs
# by answer: Keep current data moves the older data into the user's own Gesher
# folder, Import older data moves the protected data where only administrators
# can list it.
function Get-PanelDataConflictMessage([int] $Code, [string] $Choice = 'ImportLegacy') {
    if ($Code -eq 0 -and $Choice -ceq 'KeepProtected') { return Get-GesherText 'cp_data_conflict_done_keep' }
    $key = $script:PanelDataConflictTexts[$Code]
    if ($key) { return Get-GesherText $key }
    return Get-GesherText 'cp_data_conflict_failed' @($Code)
}

# From the failure dialog's Choose data button: explain both answers, then run
# the one the user chose. Keeping the current protected data is the default.
function Start-PanelDataConflict {
    $sid = $null
    try { $sid = Get-PanelDesktopSid }
    catch {
        Show-ModernMessageDialog -Title (Get-GesherText 'cp_data_conflict_title') -Message (Get-GesherText 'cp_data_conflict_unavailable') -IsError $true
        return $false
    }
    $answer = Show-ModernConfirmDialog -Title (Get-GesherText 'cp_data_conflict_title') `
        -Message (Get-GesherText 'cp_data_conflict_choose') -Detail (Get-GesherText 'cp_data_conflict_choose_detail') `
        -ConfirmText (Get-GesherText 'cp_data_conflict_keep') -AlternativeText (Get-GesherText 'cp_data_conflict_import') `
        -CancelText (Get-GesherText 'cp_update_cancel') -IsWarning
    $choice = switch ($answer) { 'confirm' { 'KeepProtected' } 'alternative' { 'ImportLegacy' } default { $null } }
    if (-not $choice) { return $false }
    return (Start-PanelAction 'DataConflict' @{ DesktopSid = $sid; Choice = $choice; WindowHandle = (Get-PanelWindowHandle) } (Get-GesherText 'cp_data_conflict_running'))
}

# After the elevated helper: its outcome, and after a move the offer to start
# the device again (never started without the user's answer).
function Show-PanelDataConflictResult([int] $Code, [string] $Choice = 'ImportLegacy') {
    $title = Get-GesherText 'cp_data_conflict_title'
    $message = Get-PanelDataConflictMessage $Code $Choice
    if ($Code -eq 0) {
        $start = Show-ModernConfirmDialog -Title $title -Message $message `
            -ConfirmText (Get-GesherText 'cp_btn_start') -CancelText (Get-GesherText 'cp_permission_repair_later')
        if ($start) { return (Start-PanelAction 'Device' @{ Command = 'start' }) }
        return $false
    }
    Show-ModernMessageDialog -Title $title -Message $message -IsError ($Code -ne 1223)
    return $false
}
