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
#
# Update protected runtime: a portable update never updates the protected
# runtime either, so a PC keeps the runtime it was first given while the
# portable runtime files move on, and operations added since then fail. When
# the installed runtime's version (its Setup's uninstall registration) is older
# than this portable Gesher's version (gesher-version.ini), the home screen
# shows a second card whose button runs the same Setup, the same way: the
# runtime's Setup replaces an installed runtime in place, after stopping it.
# An unknown version on either side never offers the update.

$script:PanelProtectedRuntimeSetupName = 'protected-runtime-setup.exe'
# The texts of an installation and of an update. Done follows exit code 0 and
# Cancelled ERROR_CANCELLED (1223), a declined administrator prompt; any other
# code is a run that did not complete (Failed, or WebView2 when the log says so).
$script:PanelProtectedRuntimeSetupTexts = @{
    Install = @{ Running = 'cp_protected_runtime_setup_running'; Done = 'cp_protected_runtime_setup_done'
        Cancelled = 'cp_protected_runtime_setup_cancelled'; Failed = 'cp_protected_runtime_setup_failed'
        WebView2 = 'cp_protected_runtime_setup_webview2' }
    Update = @{ Running = 'cp_protected_runtime_update_running'; Done = 'cp_protected_runtime_update_done'
        Cancelled = 'cp_protected_runtime_update_cancelled'; Failed = 'cp_protected_runtime_update_failed'
        WebView2 = 'cp_protected_runtime_update_webview2' }
}
# The runtime Setup's uninstall registration (gesher-usb-broker.iss AppId). Its
# Setup installs in 64-bit mode (ArchitecturesInstallIn64BitMode), so Inno Setup
# registers it in the 64-bit registry view, never under WOW6432Node, with the
# AppVersion it was built with as DisplayVersion: the version of the Gesher
# Setup and portable package built beside it (ci.yml).
$script:PanelProtectedRuntimeUninstallKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{D1A18A54-DB1F-44C8-BD7E-1402AF2E9531}_is1'
# The card the last Start-PanelProtectedRuntimeSetup ran (Install or Update),
# for its result's texts.
$script:ProtectedRuntimeSetupMode = $null
# The runtime Setup's own reason when the all-users WebView2 Runtime is missing
# (PrepareToInstall in gesher-usb-broker.iss), as it writes it to its log.
$script:PanelProtectedRuntimeWebView2Reason = 'Install Microsoft Edge WebView2 Runtime for all users before installing the protected Android runtime.'

# The button is offered only when all of these hold: the device's status said
# that the protected runtime is not installed (Get-PrivateDeviceStatus sets
# $script:ProtectedRuntimeMissing), this Control Center runs from a
# portable runtime directory, and the runtime's Setup is beside its files.
function Test-PanelProtectedRuntimeSetupOffered([string] $Here, [bool] $Missing) {
    if (-not $Missing) { return $false }
    return Test-PanelProtectedRuntimeSetupBeside $Here
}

# A portable runtime directory with the runtime's Setup beside its files.
function Test-PanelProtectedRuntimeSetupBeside([string] $Here) {
    if ([string]::IsNullOrEmpty($Here)) { return $false }
    if (-not (Get-GesherPortableRoot $Here)) { return $false }
    return [IO.File]::Exists((Join-Path $Here $script:PanelProtectedRuntimeSetupName))
}

# The installed runtime's version from its uninstall registration, as
# ConvertTo-GesherBuildVersion reads it (X.Y.Z or X.Y.Z.N), or $null when it is
# not registered or cannot be read or parsed. Reading HKLM needs no elevation.
function Get-PanelProtectedRuntimeInstalledVersion {
    try {
        $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
        try {
            $key = $base.OpenSubKey($script:PanelProtectedRuntimeUninstallKey, $false)
            if (-not $key) { return $null }
            try { $value = $key.GetValue('DisplayVersion', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) }
            finally { $key.Dispose() }
        } finally { $base.Dispose() }
        return ConvertTo-GesherBuildVersion $value
    } catch { return $null }
}

# True only when both versions are known and the installed one is older. An
# unknown or unparsable version, an equal one or a newer installed runtime (for
# example from a newer standard installation) never offers the update.
function Test-PanelProtectedRuntimeVersionOlder([object] $Installed, [object] $Bundled) {
    $installedVersion = ConvertTo-GesherBuildVersion $Installed
    $bundledVersion = ConvertTo-GesherBuildVersion $Bundled
    if (-not $installedVersion -or -not $bundledVersion) { return $false }
    return ([version]$installedVersion) -lt ([version]$bundledVersion)
}

# The update is offered only when all of these hold: the runtime is installed
# (a missing one is offered the installation instead), this Control Center
# runs from a portable runtime directory with the runtime's Setup beside its
# files, and the installed runtime is older than this portable Gesher. The
# registry and gesher-version.ini are read only once the cheap checks pass.
function Test-PanelProtectedRuntimeUpdateOffered([string] $Here, [bool] $Missing) {
    if ($Missing -or -not (Test-PanelProtectedRuntimeSetupBeside $Here)) { return $false }
    return Test-PanelProtectedRuntimeVersionOlder (Get-PanelProtectedRuntimeInstalledVersion) (Get-GesherInstalledVersion $Here)
}

# Which card is offered now: Install, Update or neither ($null).
function Get-PanelProtectedRuntimeSetupMode {
    $missing = [bool]$script:ProtectedRuntimeMissing
    if (Test-PanelProtectedRuntimeSetupOffered $here $missing) { return 'Install' }
    if (Test-PanelProtectedRuntimeUpdateOffered $here $missing) { return 'Update' }
    return $null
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

function Get-PanelProtectedRuntimeSetupMessage([int] $Code, [bool] $NeedsWebView2 = $false, [string] $Mode = 'Install') {
    $texts = $script:PanelProtectedRuntimeSetupTexts[$Mode]
    if (-not $texts) { throw 'Unknown protected runtime Setup mode.' }
    if ($Code -eq 0) { return Get-GesherText $texts.Done }
    if ($Code -eq 1223) { return Get-GesherText $texts.Cancelled }
    if ($NeedsWebView2) { return Get-GesherText $texts.WebView2 }
    return Get-GesherText $texts.Failed @($Code)
}

# Shows the card that is offered, if any (Refresh-Dashboard): the installation
# card, or else the update card.
function Update-ProtectedRuntimeView {
    $view = $script:ProtectedRuntimeView
    if (-not $view) { return }
    $mode = Get-PanelProtectedRuntimeSetupMode
    foreach ($entry in @(@{ Card = $view.Card; Mode = 'Install' }, @{ Card = $view.UpdateCard; Mode = 'Update' })) {
        if (-not $entry.Card) { continue }
        $visibility = if ($mode -ceq $entry.Mode) { 'Visible' } else { 'Collapsed' }
        if ([string]$entry.Card.Visibility -cne $visibility) { $entry.Card.Visibility = $visibility }
    }
}

# From the cards' buttons, and only from them: the runtime Setup runs as a
# panel action, which disables the buttons while it runs. What runs follows
# what is offered when the button is pressed, read again then; with nothing
# offered any longer the cards are hidden. An update stops a running device
# and its apps (the runtime's Setup stops the installed runtime before
# replacing it), so with the device running it asks first.
function Start-PanelProtectedRuntimeSetup {
    $mode = Get-PanelProtectedRuntimeSetupMode
    if (-not $mode) {
        Update-ProtectedRuntimeView
        return $false
    }
    if ($mode -ceq 'Update' -and $script:ViewState -and $script:ViewState.Device -eq $true) {
        $confirmed = Show-ModernConfirmDialog -Title (Get-GesherText 'cp_protected_runtime_setup_title') `
            -Message (Get-GesherText 'cp_protected_runtime_update_confirm') -ConfirmText (Get-GesherText 'cp_protected_runtime_update_button') `
            -CancelText (Get-GesherText 'cp_permission_repair_later') -IsWarning
        if (-not $confirmed) { return $false }
    }
    $script:ProtectedRuntimeSetupMode = $mode
    $running = Get-GesherText $script:PanelProtectedRuntimeSetupTexts[$mode].Running
    return (Start-PanelAction 'ProtectedRuntimeSetup' @{ Log = (Get-PanelProtectedRuntimeSetupLog $root); WindowHandle = (Get-PanelWindowHandle) } $running)
}

# After the runtime Setup: once installed or updated, the offer to start the
# device (never started without the user's answer); after an update that left
# the device running, only that it was updated. A declined administrator
# prompt is only said in the status line; any other code is an error with its
# code.
function Show-PanelProtectedRuntimeSetupResult([int] $Code, [string] $Log) {
    $mode = if ($script:ProtectedRuntimeSetupMode -ceq 'Update') { 'Update' } else { 'Install' }
    $script:ProtectedRuntimeSetupMode = $null
    $title = Get-GesherText 'cp_protected_runtime_setup_title'
    if ($Code -eq 0) {
        if ($mode -ceq 'Update' -and $script:ViewState -and $script:ViewState.Device -eq $true) {
            Show-ModernMessageDialog -Title $title -Message (Get-GesherText 'cp_protected_runtime_update_finished') -IsError $false
            return $false
        }
        $start = Show-ModernConfirmDialog -Title $title -Message (Get-PanelProtectedRuntimeSetupMessage 0 $false $mode) `
            -ConfirmText (Get-GesherText 'cp_btn_start') -CancelText (Get-GesherText 'cp_permission_repair_later')
        if ($start) { return (Start-PanelAction 'Device' @{ Command = 'start' }) }
        return $false
    }
    if ($Code -eq 1223) {
        $statusMessage.Text = Get-PanelProtectedRuntimeSetupMessage 1223 $false $mode
        return $false
    }
    $needsWebView2 = $Log -and (Test-PanelProtectedRuntimeSetupNeedsWebView2 $Log)
    Show-ModernMessageDialog -Title $title -Message (Get-PanelProtectedRuntimeSetupMessage $Code $needsWebView2 $mode) -IsError $true
    return $false
}
