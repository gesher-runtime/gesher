# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([ValidateSet('Open','Export')][string] $Action, [string] $ProfileRoot)
# This helper stays unelevated. Only the authenticated native export operation
# requests UAC; neither collection nor browsing needs a running Android device.
function Get-PanelLogsLocation([string] $Runtime, [string] $ProfileRoot) {
    $native = Join-Path $Runtime 'gesher-app.exe'
    if (-not [IO.File]::Exists($native)) { return Join-Path $ProfileRoot 'logs' }
    # Windows PowerShell 5.1 turns native stderr into ErrorRecords. Inspect
    # the real exit status even when a failed/cancelled native call writes one.
    $previousPreference = $ErrorActionPreference
    $global:LASTEXITCODE = $null
    $code = $null
    try {
        $ErrorActionPreference = 'Continue'
        $path = @(& $native logs-location 2>$null)
        $code = $LASTEXITCODE
    } finally { $ErrorActionPreference = $previousPreference }
    if ($code -eq 1223) { throw [OperationCanceledException]::new('UAC cancelled') }
    if ($null -eq $code -or $code -ne 0 -or $path.Count -ne 1 -or -not [IO.Path]::IsPathRooted([string]$path[0])) {
        throw 'Could not resolve the protected logs location. Check that the installed broker matches this runtime.'
    }
    return [string]$path[0]
}
function Open-PanelLogsFolder(
    [Parameter(Mandatory=$true)][string] $Runtime,
    [Parameter(Mandatory=$true)][string] $ProfileRoot,
    [Parameter(Mandatory=$true)][string] $Logs
) {
    # Explorer's Continue prompt can grant the desktop user access to protected
    # data and make the next runtime launch fail its ACL validation. Protected
    # logs always use the export path, including when this process can list them.
    if ([IO.File]::Exists((Join-Path $Runtime 'gesher-app.exe'))) { return $false }
    # Only the legacy profile folder may be browsed. If a native executable
    # disappears after location resolution, its protected path stays export-only.
    $legacy = [IO.Path]::GetFullPath((Join-Path $ProfileRoot 'logs'))
    if (-not [string]::Equals([IO.Path]::GetFullPath($Logs), $legacy, [StringComparison]::OrdinalIgnoreCase)) {
        return $false
    }
    # Enumeration checks actual list access, not only existence. Do not create
    # an obsolete folder when the protected runtime has not started yet.
    $null = Get-ChildItem -LiteralPath $Logs -Force -ErrorAction Stop
    Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('"' + $Logs + '"')
    return $true
}
# A failed broker lookup must not prevent the user from collecting the
# desktop logs that are still available. Resolving a location never guesses
# a protected path, and a cancelled consent request remains a cancellation.
function Get-PanelLogsOpenMessage([string] $Runtime, [string] $ProfileRoot) {
    $logs = $null
    try {
        $logs = Get-PanelLogsLocation $Runtime $ProfileRoot
        if (Open-PanelLogsFolder $Runtime $ProfileRoot $logs) { return $null }
    } catch [OperationCanceledException] {
        throw
    } catch {
        # Unavailable locations and inaccessible folders both offer export.
    }
    if ($logs) { return Get-GesherText 'cp_logs_export_offer' @($logs) }
    return Get-GesherText 'cp_logs_unresolved_export_offer'
}
function Write-PanelDiagnosticsZip([string] $Source, [string] $Destination) {
    # Windows PowerShell targets an older .NET Framework whose ZipFile helper
    # can emit backslashes. ZIP names must use '/' on every supported host.
    $stream = [IO.File]::Open($Destination, 'CreateNew', 'Write', 'None')
    try {
        $archive = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Create, $true)
        try {
            foreach ($file in Get-ChildItem -LiteralPath $Source -Recurse -File -Force) {
                $name = $file.FullName.Substring($Source.Length + 1).Replace('\', '/')
                $entry = $archive.CreateEntry($name, [IO.Compression.CompressionLevel]::Optimal)
                $reader = [IO.File]::OpenRead($file.FullName)
                try {
                    $writer = $entry.Open()
                    try { $reader.CopyTo($writer) } finally { $writer.Dispose() }
                } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
    } finally { $stream.Dispose() }
}
function Export-PanelDiagnostics([string] $Runtime, [string] $ProfileRoot, [string] $Destination,
    [ValidateSet('Filtered','Full')][string] $Mode = 'Filtered') {
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $staging = Join-Path ([IO.Path]::GetTempPath()) ('Gesher-diagnostics-' + [Guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($staging)
    $filtered = $staging + '-filtered'
    $temporaryZip = $Destination + '.' + [Guid]::NewGuid().ToString('N') + '.tmp'
    $issues = [Collections.Generic.List[string]]::new()
    # Only these protected collection facts reach a filtered archive: a
    # numeric exit code and a fixed report flag, never a path or message.
    $protectedExitCode = $null
    $protectedReport = 'not-run'
    try {
        $native = Join-Path $Runtime 'gesher-app.exe'
        if ([IO.File]::Exists($native)) {
            $protected = Join-Path $staging 'protected'
            $process = Start-Process -FilePath $native -ArgumentList @('export-logs', ('"' + $protected + '"')) -WindowStyle Hidden -Wait -PassThru
            if ($process.ExitCode -eq 1223) { throw [OperationCanceledException]::new('UAC cancelled') }
            $protectedExitCode = [int]$process.ExitCode
            $report = Join-Path $protected 'collection.tsv'
            if ($process.ExitCode -ne 0) { $issues.Add("Protected collection exit code: $($process.ExitCode)") }
            if ([IO.File]::Exists($report)) { $protectedReport = 'present' } else {
                $protectedReport = 'missing'
                $issues.Add('The broker did not produce a collection report; protected diagnostics are missing.')
            }
        }
        # Panel/legacy logs still matter (including pre-migration history).
        $legacy = Join-Path $ProfileRoot 'logs'
        if ([IO.Directory]::Exists($legacy)) {
            $target = Join-Path $staging 'desktop'
            [void][IO.Directory]::CreateDirectory($target)
            foreach ($file in Get-ChildItem -LiteralPath $legacy -Force) {
                try {
                    if ($file.Attributes -band ([IO.FileAttributes]::ReparsePoint -bor [IO.FileAttributes]::Directory)) {
                        throw "Not a regular log file: $($file.Name)"
                    }
                    $input = [IO.File]::Open($file.FullName, 'Open', 'Read', 'ReadWrite')
                    try {
                        $output = [IO.File]::Open((Join-Path $target $file.Name), 'CreateNew', 'Write', 'None')
                        try {
                            $remaining = $input.Length
                            $buffer = New-Object byte[] 65536
                            while ($remaining -gt 0) {
                                $count = $input.Read($buffer, 0, [int][Math]::Min($remaining, $buffer.Length))
                                if ($count -eq 0) { throw 'Log truncated during collection' }
                                $output.Write($buffer, 0, $count)
                                $remaining -= $count
                            }
                        } finally { $output.Dispose() }
                    } finally { $input.Dispose() }
                } catch { $issues.Add("$($file.Name): $($_.Exception.Message)") }
            }
        } else { $issues.Add("Desktop logs folder missing: $legacy") }
        $summary = @("Collected UTC: $([DateTime]::UtcNow.ToString('o'))", "Profile: $ProfileRoot", "Runtime: $Runtime",
            'Live files were copied to their initial length; writers may append afterwards.', 'Errors (empty means collection completed):') + @($issues)
        [IO.File]::WriteAllLines((Join-Path $staging 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
        $archiveSource = $staging
        if ($Mode -eq 'Filtered') {
            . (Join-Path $PSScriptRoot 'gesher-diagnostics-filter.ps1')
            if (-not (Write-FilteredDiagnostics $staging $filtered ($issues.Count -eq 0) $protectedExitCode $protectedReport)) {
                $issues.Add('Some files could not be filtered whole and were cut short or omitted.')
            }
            $archiveSource = $filtered
        }
        Write-PanelDiagnosticsZip $archiveSource $temporaryZip
        Move-Item -LiteralPath $temporaryZip -Destination $Destination -Force
        return $issues.Count -eq 0
    } finally {
        Remove-Item -LiteralPath $temporaryZip -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $filtered -Recurse -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $staging -Recurse -Force -ErrorAction SilentlyContinue
    }
}
# Every ending of an export as one result, so the waiting window's caller
# never unwraps an exception thrown on another thread. Outcome is Complete,
# Partial (saved with collection issues), Cancelled (the administrator
# approval was declined: nothing is written) or Failed (Message says why).
function Invoke-PanelDiagnosticsExport([string] $Runtime, [string] $ProfileRoot, [string] $Destination,
    [ValidateSet('Filtered','Full')][string] $Mode = 'Filtered') {
    try {
        $complete = Export-PanelDiagnostics $Runtime $ProfileRoot $Destination $Mode
        $outcome = if ($complete) { 'Complete' } else { 'Partial' }
        return [pscustomobject]@{ Outcome = $outcome; Message = '' }
    } catch [OperationCanceledException] {
        return [pscustomobject]@{ Outcome = 'Cancelled'; Message = '' }
    } catch {
        return [pscustomobject]@{ Outcome = 'Failed'; Message = [string]$_.Exception.Message }
    }
}
# Runs the export in a background runspace, so the waiting window keeps
# painting while UAC and large logs take minutes. The worker loads this same
# file, so it collects exactly what a direct call would, under Stop as here.
function Start-PanelDiagnosticsExport([string] $Runtime, [string] $ProfileRoot, [string] $Destination,
    [ValidateSet('Filtered','Full')][string] $Mode = 'Filtered', [string] $Helper = $PSCommandPath) {
    $powerShell = [PowerShell]::Create()
    try {
        # Loading the file sets its own parameters ($Action, $ProfileRoot) in
        # this scope, so the worker's names must not match them.
        $work = {
            param($exportHelper, $exportRuntime, $exportProfile, $exportDestination, $exportMode)
            $ErrorActionPreference = 'Stop'
            $ProgressPreference = 'SilentlyContinue'
            . $exportHelper
            Invoke-PanelDiagnosticsExport $exportRuntime $exportProfile $exportDestination $exportMode
        }
        $null = $powerShell.AddScript($work.ToString()).AddArgument($Helper).AddArgument($Runtime)
        $null = $powerShell.AddArgument($ProfileRoot).AddArgument($Destination).AddArgument($Mode)
        return [pscustomobject]@{ PowerShell = $powerShell; Handle = $powerShell.BeginInvoke() }
    } catch {
        $powerShell.Dispose()
        throw
    }
}
# The worker's result; a worker that could not run at all is a failure.
function Receive-PanelDiagnosticsExport($Worker) {
    try {
        $results = @($Worker.PowerShell.EndInvoke($Worker.Handle))
        $last = if ($results.Count) { $results[-1] } else { $null }
        if ($last -and $last.PSObject.Properties['Outcome'] -and
            @('Complete', 'Partial', 'Cancelled', 'Failed') -ccontains [string]$last.Outcome) { return $last }
        $failure = @($Worker.PowerShell.Streams.Error) | Select-Object -First 1
        $message = if ($failure) { [string]$failure.Exception.Message } else { 'The export ended without a result.' }
        return [pscustomobject]@{ Outcome = 'Failed'; Message = $message }
    } catch {
        $inner = $_.Exception
        while ($inner.InnerException) { $inner = $inner.InnerException }
        return [pscustomobject]@{ Outcome = 'Failed'; Message = [string]$inner.Message }
    } finally { try { $Worker.PowerShell.Dispose() } catch { } }
}
function Get-PanelDiagnosticsFlowDirection {
    $catalog = $script:GesherUiCatalog
    if ($catalog -and $script:GesherUiLanguage) {
        $language = $catalog.languages.PSObject.Properties[[string]$script:GesherUiLanguage]
        if ($language -and $language.Value.rtl) { return 'RightToLeft' }
    }
    return 'LeftToRight'
}
# A message box of the export. Owned by the waiting window while it is still
# shown, so it comes up in front with it. Only the messages added with the
# waiting window (#951) follow the display language's reading order
# ($InLanguageOrder); the existing ones keep their rendering.
function Show-PanelDiagnosticsMessage([string] $Text, [string] $Buttons = 'OK', [string] $Icon = 'Information',
    [string] $Default = 'None', $Owner = $null, [bool] $InLanguageOrder = $false) {
    $options = [System.Windows.MessageBoxOptions]::None
    if ($InLanguageOrder -and (Get-PanelDiagnosticsFlowDirection) -eq 'RightToLeft') {
        $options = [System.Windows.MessageBoxOptions]::RtlReading -bor [System.Windows.MessageBoxOptions]::RightAlign
    }
    $caption = Get-GesherText 'cp_title'
    $button = [System.Windows.MessageBoxButton]$Buttons
    $image = [System.Windows.MessageBoxImage]$Icon
    $result = [System.Windows.MessageBoxResult]$Default
    if ($Owner) {
        return [System.Windows.MessageBox]::Show([System.Windows.Window]$Owner, $Text, $caption, $button, $image, $result, $options)
    }
    return [System.Windows.MessageBox]::Show($Text, $caption, $button, $image, $result, $options)
}
# A line in the Control Center log (logs\control-panel.log), in Write-PanelLog's
# format; this helper runs in a process of its own. Never fails the caller.
function Write-PanelDiagnosticsLog([string] $Message) {
    try {
        $file = $script:PanelDiagnosticsLogFile
        if (-not $file) { return }
        $directory = Split-Path -Parent $file
        if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
        [IO.File]::AppendAllText($file,
            "$([DateTime]::Now.ToString('yyyy-MM-dd HH:mm:ss')) $Message`r`n", [Text.UTF8Encoding]::new($false))
    } catch { }
}
# The window shown while an export runs (#951). It only informs: it is not
# topmost, so a UAC prompt on the normal desktop (when the secure desktop is
# off) is never covered, and it takes no input. It is in the taskbar, beside
# the flashing shield of a UAC prompt Windows started minimized.
function New-PanelDiagnosticsWaitWindow {
    $flowDirection = Get-PanelDiagnosticsFlowDirection
    [xml]$xaml = @"
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        Width="500" SizeToContent="Height"
        WindowStartupLocation="CenterScreen"
        ResizeMode="NoResize"
        ShowInTaskbar="True"
        Topmost="False"
        WindowStyle="None"
        AllowsTransparency="True"
        FlowDirection="$flowDirection"
        FontFamily="Segoe UI Variable, Segoe UI, Tahoma, Arial"
        Background="Transparent">
    <Border Padding="30" Background="#F7F8FF" CornerRadius="30" Margin="14"
            BorderBrush="#E4E7F0" BorderThickness="1">
        <Border.Effect>
            <DropShadowEffect Color="#273246" BlurRadius="26" ShadowDepth="7" Opacity="0.24"/>
        </Border.Effect>
        <StackPanel>
            <TextBlock Name="WaitHeading" FontSize="22" FontWeight="SemiBold" Foreground="#191C20"/>
            <TextBlock Name="WaitText" FontSize="13" Foreground="#44474E" TextWrapping="Wrap" Margin="0,10,0,18"/>
            <ProgressBar Name="WaitProgress" IsIndeterminate="True" Height="6" Foreground="#415F91" Background="#E0E2EC" BorderThickness="0"/>
        </StackPanel>
    </Border>
</Window>
"@
    $wait = [System.Windows.Markup.XamlReader]::Load([System.Xml.XmlNodeReader]::new($xaml))
    # Translations are set as text, never parsed as XAML.
    $wait.Title = Get-GesherText 'cp_logs_export_wait_title'
    $wait.FindName('WaitHeading').Text = Get-GesherText 'cp_logs_export_wait_title'
    $wait.FindName('WaitText').Text = Get-GesherText 'cp_logs_export_wait'
    $icon = Join-Path $PSScriptRoot 'gesher.ico'
    if ([IO.File]::Exists($icon)) {
        try {
            $stream = [IO.File]::OpenRead($icon)
            try {
                $frame = [System.Windows.Media.Imaging.BitmapFrame]::Create($stream,
                    [System.Windows.Media.Imaging.BitmapCreateOptions]::None,
                    [System.Windows.Media.Imaging.BitmapCacheOption]::OnLoad)
                $frame.Freeze()
                $wait.Icon = $frame
            } finally { $stream.Dispose() }
        } catch { }
    }
    return $wait
}
# Shows the waiting window until the export ends, however it ends; the user
# cannot close it before then. $Start starts the worker only once the window
# has rendered, and the window never activates itself afterwards, so it does
# not take the focus from a UAC prompt shown on the normal desktop. $Finish
# runs with the result and the still visible window (as the owner of any
# message) before the window closes; if that fails, it runs again with no
# owner after the window closed, so an ending is never silent. If the window
# cannot be shown, the reason goes to the Control Center log and the export is
# still run, awaited and finished.
function Wait-PanelDiagnosticsExport([scriptblock] $Start, [scriptblock] $Finish = $null, [int] $PollMs = 200) {
    $state = @{ Done = $false; Result = $null; Worker = $null; Started = $false; FinishFailed = $false }
    $begin = {
        $state.Started = $true
        try { $state.Worker = & $Start } catch {
            $state.Result = [pscustomobject]@{ Outcome = 'Failed'; Message = [string]$_.Exception.Message }
        }
    }
    $finishWith = {
        param($owner)
        if (-not $Finish) { return }
        try { & $Finish $state.Result $owner } catch {
            if ($owner) { $state.FinishFailed = $true }
            else { Write-PanelDiagnosticsLog "diagnostics export message: $($_.Exception.Message)" }
        }
    }
    $wait = $null
    try { $wait = New-PanelDiagnosticsWaitWindow } catch {
        Write-PanelDiagnosticsLog "diagnostics waiting window: $($_.Exception.Message)"
    }
    if ($wait) {
        $timer = [System.Windows.Threading.DispatcherTimer]::new()
        $timer.Interval = [TimeSpan]::FromMilliseconds($PollMs)
        $wait.Add_Closing({ param($source, $e) if (-not $state.Done) { $e.Cancel = $true } })
        $wait.Add_ContentRendered({
            if ($state.Started) { return }
            & $begin
            $timer.Start()
        })
        $timer.Add_Tick({
            if (-not $state.Result -and -not $state.Worker.Handle.IsCompleted) { return }
            $timer.Stop()
            try {
                if (-not $state.Result) { $state.Result = Receive-PanelDiagnosticsExport $state.Worker }
                & $finishWith $wait
            } catch { } finally {
                $state.Done = $true
                $wait.Close()
            }
        })
        try { [void]$wait.ShowDialog() } catch {
            Write-PanelDiagnosticsLog "diagnostics waiting window: $($_.Exception.Message)"
        } finally { $timer.Stop() }
        if ($state.FinishFailed) { & $finishWith $null }
    }
    if (-not $state.Done) {
        $state.Done = $true
        if ($wait) { try { $wait.Close() } catch { } }
        if (-not $state.Started) { & $begin }
        if (-not $state.Result) {
            [void]$state.Worker.Handle.AsyncWaitHandle.WaitOne()
            $state.Result = Receive-PanelDiagnosticsExport $state.Worker
        }
        & $finishWith $null
    }
    return $state.Result
}
# The message for an ended export, if any. Complete shows none: Explorer
# selects the file instead.
function Show-PanelDiagnosticsOutcome($Result, $Owner = $null) {
    switch ($Result.Outcome) {
        'Partial' { [void](Show-PanelDiagnosticsMessage (Get-GesherText 'cp_logs_partial') 'OK' 'Warning' 'None' $Owner) }
        'Cancelled' { [void](Show-PanelDiagnosticsMessage (Get-GesherText 'cp_logs_cancelled') 'OK' 'Information' 'None' $Owner $true) }
        'Failed' {
            [void](Show-PanelDiagnosticsMessage (Get-GesherText 'cp_open_logs_failed' @($Result.Message)) 'OK' 'Error' 'None' $Owner)
        }
    }
}
if ($Action) {
    $ErrorActionPreference = 'Stop'
    Add-Type -AssemblyName PresentationFramework
    . (Join-Path $PSScriptRoot 'gesher-ui.ps1')
    if ($ProfileRoot) { $script:PanelDiagnosticsLogFile = Join-Path $ProfileRoot 'logs/control-panel.log' }
    try {
        if ($Action -eq 'Open') {
            $message = Get-PanelLogsOpenMessage $PSScriptRoot $ProfileRoot
            if ($null -eq $message) { exit 0 }
            $answer = [System.Windows.MessageBox]::Show($message,
                (Get-GesherText 'cp_title'), 'YesNo', 'Information')
            if ($answer -ne 'Yes') { exit 0 }
        }
        # Filtered is the default, including the Open fallback and error dialogs.
        # A full archive needs a separate explicit choice on every export.
        $mode = 'Filtered'
        $choice = [System.Windows.MessageBox]::Show((Get-GesherText 'cp_logs_choose_mode'),
            (Get-GesherText 'cp_title'), 'YesNoCancel', 'Question', 'Yes')
        if ($choice -eq 'Cancel') { exit 0 }
        if ($choice -eq 'No') { $mode = 'Full' }
        $picker = [Microsoft.Win32.SaveFileDialog]::new()
        $picker.Filter = 'ZIP (*.zip)|*.zip'
        $picker.FileName = ('Gesher-diagnostics-' + $mode.ToLowerInvariant() + '-') + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.zip'
        if (-not $picker.ShowDialog()) { exit 0 }
        # The waiting window stays up while the export runs (UAC included) and
        # its outcome message comes up over it, then it closes on every path.
        $helper = Join-Path $PSScriptRoot 'gesher-diagnostics.ps1'
        $result = Wait-PanelDiagnosticsExport { Start-PanelDiagnosticsExport $PSScriptRoot $ProfileRoot $picker.FileName $mode $helper } {
            param($result, $owner) Show-PanelDiagnosticsOutcome $result $owner
        }
        # A declined approval creates no archive; its message was shown.
        if ($result.Outcome -eq 'Cancelled') { exit 0 }
        if ($result.Outcome -eq 'Failed') { exit 1 }
        Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('/select,"' + $picker.FileName + '"')
    } catch [OperationCanceledException] {
        # A declined location lookup (Open) produces no archive and no notice.
        exit 0
    } catch {
        [void][System.Windows.MessageBox]::Show((Get-GesherText 'cp_open_logs_failed' @($_.Exception.Message)),
            (Get-GesherText 'cp_title'), 'OK', 'Error')
        exit 1
    }
}
