# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Open by default (OpenByDefault.java, docs/app-links.md): Android Settings' AppLaunchSettings
# for one app, read and set in the background through `gesher-app open-by-default`.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# A link as the device encodes it (OpenByDefault.encode): a safe command-line argument.
function Test-PanelLinkDomain([string] $domain) {
    return $domain.Length -gt 0 -and $domain.Length -le 4096 -and $domain -cmatch '^[A-Za-z0-9.*%-]+$'
}

# The device's answer among the launcher's other output: "open-by-default<TAB>links<TAB>
# allowed|disallowed", then "open-by-default<TAB>link<TAB>DOMAIN<TAB>verified|selected|none"
# with "<TAB>OWNER<TAB>verified|selected" when another app opens the link. $null without the
# links row; malformed rows are left out.
function ConvertFrom-OpenByDefaultOutput([string[]] $lines) {
    $allowed = $null
    $links = [Collections.Generic.List[object]]::new()
    foreach ($line in $lines) {
        if ($line -cmatch '^open-by-default\tlinks\t(allowed|disallowed)\s*$') {
            $allowed = $Matches[1] -ceq 'allowed'
        } elseif ($line -cmatch '^open-by-default\tlink\t([A-Za-z0-9.*%-]+)\t(verified|selected|none)(?:\t([A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)\t(verified|selected))?\s*$' -and
                (Test-PanelLinkDomain $Matches[1])) {
            $domain = $Matches[1]
            try { $name = [Uri]::UnescapeDataString($domain) } catch { continue }
            $links.Add([PSCustomObject]@{
                Domain = $domain; Name = $name; State = $Matches[2]
                Owner = $(if ($Matches[3]) { $Matches[3] } else { $null })
                OwnerState = $(if ($Matches[4]) { $Matches[4] } else { $null })
            })
        }
    }
    if ($null -eq $allowed) { return $null }
    return [PSCustomObject]@{ Allowed = [bool]$allowed; Links = $links.ToArray() }
}

# A query's or change's answer: the state, or $null when the device could not answer.
function Read-OpenByDefaultResult($result) {
    if ($null -eq $result -or $result.ExitCode -ne 0) { return $null }
    return ConvertFrom-OpenByDefaultOutput $result.Lines
}

# The arguments of one operation: the state ('status'), 'allow' or 'deny' Open supported
# links, or 'select' or 'unselect' one link. $null for anything else.
function Get-OpenByDefaultArguments([string] $pkg, [string] $operation = 'status', [string] $domain = $null) {
    if (-not (Test-PanelPackageName $pkg)) { return $null }
    switch -CaseSensitive ($operation) {
        'status' { return ,[string[]]@($pkg) }
        { $_ -cin 'allow', 'deny' } { return ,[string[]]@($pkg, $operation) }
        { $_ -cin 'select', 'unselect' } {
            if (-not (Test-PanelLinkDomain $domain)) { return $null }
            return ,[string[]]@($pkg, $operation, $domain)
        }
    }
    return $null
}

# Synchronous forms (diagnostics and tests; the dialog uses the background worker).
function Get-AppOpenByDefault([string] $pkg) {
    $arguments = Get-OpenByDefaultArguments $pkg
    if (-not $arguments) { return $null }
    return Read-OpenByDefaultResult (Invoke-PanelSpecialAccess $arguments 'open-by-default')
}

function Set-AppOpenByDefault([string] $pkg, [string] $operation, [string] $domain = $null) {
    $arguments = Get-OpenByDefaultArguments $pkg $operation $domain
    if (-not $arguments -or $operation -ceq 'status') { return $null }
    return Read-OpenByDefaultResult (Invoke-PanelSpecialAccess $arguments 'open-by-default')
}

# The label the app list shows for a package, or the package itself.
function Get-PanelAppLabel([string] $pkg) {
    $item = @($script:ViewState.AppItems) | Where-Object { $_ -and $_.Package -ceq $pkg } | Select-Object -First 1
    if ($item -and $item.Label) { return [string]$item.Label }
    return $pkg
}

# A request's visit (ADR 0087) becomes visible with this screen when it is about this app
# and no App info of the visit is showing yet.
function Set-PanelOpenByDefaultVisible([string] $pkg) {
    if ($script:ShowingPackage -ceq $pkg -and -not $script:SettingsVisitVisible) {
        $script:SettingsVisitVisible = $true
        Send-PanelSettingsShown $script:ShowingTokens.ToArray()
    }
}

# Changes still running as the screen closes: the visit's close waits for them, so the app
# reads the user's choice when it resumes.
function Add-PanelVisitMutations([object[]] $workers) {
    if ($script:SettingsVisitVisible) { $script:SettingsVisitMutations = @($script:SettingsVisitMutations) + $workers }
    foreach ($worker in $workers) { $script:OrphanSpecialAccessWorkers.Add($worker) }
}

# Fills the dialog's LinksPanel: the Open supported links switch, the verified links (not the
# user's to change, as in Settings), and the other supported links, each selected or not. A
# link another app has verified cannot be selected; one another app has selected moves here.
# Everything is read and changed in background runspaces; each change shows what the
# device answers. One change runs at a time.
function Initialize-PanelOpenByDefaultControls($dialog, [string] $pkg) {
    if (-not (Test-PanelPackageName $pkg)) { return }
    $panel = $dialog.FindName('LinksPanel')
    $status = $dialog.FindName('LinksStatus')
    $allowedBox = $dialog.FindName('LinksAllowed')
    $content = $dialog.FindName('LinksContent')
    $verifiedTitle = $dialog.FindName('LinksVerifiedTitle')
    $verifiedNote = $dialog.FindName('LinksVerifiedNote')
    $verifiedList = $dialog.FindName('LinksVerifiedList')
    $supportedTitle = $dialog.FindName('LinksSupportedTitle')
    $supportedList = $dialog.FindName('LinksSupportedList')
    $none = $dialog.FindName('LinksNone')
    $errorText = $dialog.FindName('LinksError')
    $panel.Visibility = 'Visible'
    $allowedBox.Content = Get-GesherText 'cp_links_open_supported'
    $dialog.FindName('LinksCategory').Text = Get-GesherText 'cp_links_category'
    $verifiedNote.Text = Get-GesherText 'cp_links_verified_note'
    $none.Text = Get-GesherText 'cp_links_none'
    $status.Text = Get-GesherText 'cp_links_loading'
    $status.Visibility = 'Visible'
    $state = @{ Query = $null; Change = $null; Changing = $null; Closed = $false; Links = $null }
    $orphanWorkers = $script:OrphanSpecialAccessWorkers
    # GetNewClosure owns a dynamic module. Bind the panel's commands before
    # entering it so callbacks retain the script's helpers for -Command callers.
    $startWorker = Get-Command Start-PanelSpecialAccess
    $workerDone = Get-Command Test-PanelSpecialAccessDone
    $receiveWorker = Get-Command Receive-PanelSpecialAccess
    $readResult = Get-Command Read-OpenByDefaultResult
    $arguments = Get-Command Get-OpenByDefaultArguments
    $appLabel = Get-Command Get-PanelAppLabel
    $uiText = Get-Command Get-GesherText
    $panelLog = Get-Command Write-PanelLog
    $visible = Get-Command Set-PanelOpenByDefaultVisible
    $keepMutations = Get-Command Add-PanelVisitMutations
    $showError = {
        param([string] $key, [object[]] $values = @())
        $errorText.Text = & $uiText $key $values
        $errorText.Visibility = 'Visible'
    }.GetNewClosure()
    # Starts one change; the controls wait for the device's answer.
    $change = {
        param([string] $operation, [string] $domain, [string] $label)
        if ($state.Closed -or $state.Query -or $state.Change) { return $false }
        $errorText.Visibility = 'Collapsed'
        $wanted = & $arguments $pkg $operation $domain
        if (-not $wanted) { return $false }
        try { $state.Change = & $startWorker $wanted 'open-by-default' }
        catch {
            & $panelLog "open by default: $($_.Exception.Message)"
            & $showError 'cp_links_failed' @($label)
            return $false
        }
        $state.Changing = $label
        $allowedBox.IsEnabled = $false
        $content.IsEnabled = $false
        return $true
    }.GetNewClosure()
    $render = {
        param($answer)
        $state.Links = $answer
        $status.Visibility = 'Collapsed'
        $allowedBox.Visibility = 'Visible'
        $allowedBox.IsEnabled = $true
        $allowedBox.IsChecked = [bool]$answer.Allowed
        $content.Visibility = 'Visible'
        # As in Settings, the links follow the switch: off, none opens in the app.
        $content.IsEnabled = [bool]$answer.Allowed
        $verifiedList.Children.Clear()
        $supportedList.Children.Clear()
        $verified = @($answer.Links | Where-Object { $_.State -ceq 'verified' })
        $supported = @($answer.Links | Where-Object { $_.State -cne 'verified' })
        $verifiedTitle.Text = & $uiText 'cp_links_verified' @($verified.Count)
        $verifiedTitle.Visibility = if ($verified.Count) { 'Visible' } else { 'Collapsed' }
        $verifiedNote.Visibility = $verifiedTitle.Visibility
        $supportedTitle.Text = & $uiText 'cp_links_supported' @($supported.Count)
        $supportedTitle.Visibility = if ($supported.Count) { 'Visible' } else { 'Collapsed' }
        $none.Visibility = if ($answer.Links.Count) { 'Collapsed' } else { 'Visible' }
        # A closure made here captures this scope's variables only.
        $changeLink = $change
        foreach ($link in @($verified + $supported)) {
            $box = [System.Windows.Controls.CheckBox]::new()
            $box.Margin = [System.Windows.Thickness]::new(0, 2, 0, 2)
            $box.Tag = $link
            $text = [System.Windows.Controls.StackPanel]::new()
            $name = [System.Windows.Controls.TextBlock]::new()
            $name.Text = $link.Name
            $name.FontSize = 13
            $name.TextWrapping = 'Wrap'
            # A host name reads left to right in a right-to-left panel too.
            $name.FlowDirection = [System.Windows.FlowDirection]::LeftToRight
            $name.TextAlignment = if ($dialog.FlowDirection -eq [System.Windows.FlowDirection]::RightToLeft) { 'Right' } else { 'Left' }
            [void]$text.Children.Add($name)
            if ($link.State -ceq 'verified') {
                # Verified links open here automatically; they are not the user's choice.
                $box.IsChecked = $true
                $box.IsEnabled = $false
            } else {
                $box.IsChecked = $link.State -ceq 'selected'
                if ($link.Owner) {
                    $owner = [System.Windows.Controls.TextBlock]::new()
                    $owner.Text = & $uiText 'cp_links_opens_in' @(& $appLabel $link.Owner)
                    $owner.FontSize = 11
                    $owner.TextWrapping = 'Wrap'
                    $owner.Opacity = 0.75
                    [void]$text.Children.Add($owner)
                    # Another app's verified link cannot be selected (ERROR_UNABLE_TO_APPROVE);
                    # this app's own selection can still be removed.
                    if ($link.OwnerState -ceq 'verified' -and $link.State -cne 'selected') { $box.IsEnabled = $false }
                }
                $box.Add_Click({
                    param($sender, $e)
                    $entry = $sender.Tag
                    $wanted = [bool]$sender.IsChecked
                    if (-not (& $changeLink $(if ($wanted) { 'select' } else { 'unselect' }) $entry.Domain $entry.Name)) {
                        $sender.IsChecked = -not $wanted
                    }
                }.GetNewClosure())
            }
            $box.Content = $text
            if ($link.State -ceq 'verified') { [void]$verifiedList.Children.Add($box) }
            else { [void]$supportedList.Children.Add($box) }
        }
    }.GetNewClosure()
    $allowedBox.Add_Click({
        $wanted = [bool]$allowedBox.IsChecked
        if (-not (& $change $(if ($wanted) { 'allow' } else { 'deny' }) $null ([string]$allowedBox.Content))) {
            $allowedBox.IsChecked = -not $wanted
        }
    }.GetNewClosure())
    $timer = [System.Windows.Threading.DispatcherTimer]::new()
    $timer.Interval = [TimeSpan]::FromMilliseconds(100)
    $timer.Add_Tick({
        if ($state.Closed) { return }
        try {
            if ($state.Query -and (& $workerDone $state.Query)) {
                $answer = & $readResult (& $receiveWorker $state.Query)
                $state.Query = $null
                if ($null -eq $answer) {
                    $status.Visibility = 'Collapsed'
                    & $showError 'cp_links_unavailable'
                } else { & $render $answer }
            }
            if ($state.Change -and (& $workerDone $state.Change)) {
                $answer = & $readResult (& $receiveWorker $state.Change)
                $state.Change = $null
                if ($null -eq $answer) {
                    # Nothing is known to have changed: show the last state the device gave.
                    if ($state.Links) { & $render $state.Links }
                    & $showError 'cp_links_failed' @($state.Changing)
                } else { & $render $answer }
                $state.Changing = $null
            }
        } catch {
            # A failure here must not leave the dialog loading forever or end the panel.
            & $panelLog "open by default dialog: $($_.Exception.Message)"
            $status.Visibility = 'Collapsed'
            & $showError 'cp_links_unavailable'
        }
    }.GetNewClosure())
    $dialog.Add_Loaded({
        if ($state.Closed) { return }
        & $visible $pkg
        try { $state.Query = & $startWorker (& $arguments $pkg) 'open-by-default' }
        catch {
            & $panelLog "open by default: $($_.Exception.Message)"
            $status.Visibility = 'Collapsed'
            & $showError 'cp_links_unavailable'
            return
        }
        $timer.Start()
    }.GetNewClosure())
    $dialog.Add_Closed({
        $state.Closed = $true
        $timer.Stop()
        # Answers still running are disposed by the live timer once they finish.
        if ($state.Query) { $orphanWorkers.Add($state.Query); $state.Query = $null }
        if ($state.Change) { & $keepMutations @($state.Change); $state.Change = $null }
    }.GetNewClosure())
}

# The app's Open by default screen. From a request (ADR 0087: APP_OPEN_BY_DEFAULT_SETTINGS)
# it is the visit's screen; from App info, a screen of its own over it.
function Show-OpenByDefaultDialog([string] $pkg, [System.Windows.Window] $OwnerWindow = $null) {
    if (-not (Test-PanelPackageName $pkg)) { return }
    $item = @($script:ViewState.AppItems) | Where-Object { $_ -and $_.Package -ceq $pkg } | Select-Object -First 1
    if (-not $item) {
        Refresh-Dashboard
        $item = @($script:ViewState.AppItems) | Where-Object { $_ -and $_.Package -ceq $pkg } | Select-Object -First 1
    }
    if (-not $item) { return }
    $label = if ($item.Label) { [string]$item.Label } else { $pkg }
    $null = Show-ModernConfirmDialog `
        -Title (Get-GesherText 'cp_links_title') `
        -SubTitle $label `
        -Message (Get-GesherText 'cp_links_intro') `
        -Detail (Get-GesherText 'cp_links_footer') `
        -CancelText (Get-GesherText 'cp_app_info_close') `
        -IconImage $item.IconImage `
        -OpenByDefaultPackage $pkg `
        -OwnerWindow $OwnerWindow `
        -CancelIsDefault `
        -CloseOnly
}
