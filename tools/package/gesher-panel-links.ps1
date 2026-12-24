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

# --- Open a link in an app (issue #958) ---------------------------------------------------
# Android opens a link in an app only when the app's host verified it or the user selected
# it (Open by default); any other link opens in the browser, the PC's here, even when the
# app declares it. On a phone the user can still pick the app; here the user pastes the
# link, Gesher lists the installed apps whose own filters open it (`gesher-app view-targets
# URL`, ViewTargets.java: the package-restricted VIEW that `view` starts, so without domain
# verification), and the chosen app gets it through `gesher-app view PACKAGE URL`.

# The pasted text as the one argument both commands take: an absolute http or https URL
# with a host and no user name, in its encoded ASCII form (an internationalized host as
# punycode, spaces and quotes escaped), at most 2048 characters. $null for anything else.
function ConvertTo-PanelViewUrl([string] $text) {
    if ($null -eq $text) { return $null }
    $text = $text.Trim()
    if (-not $text -or $text.Length -gt 2048) { return $null }
    $uri = $null
    if (-not [Uri]::TryCreate($text, [UriKind]::Absolute, [ref]$uri)) { return $null }
    if (($uri.Scheme -cne 'http' -and $uri.Scheme -cne 'https') -or -not $uri.Host -or $uri.UserInfo) { return $null }
    # Windows PowerShell 5.1's Uri writes an IPv6 host in full; IPAddress gives the same
    # compressed form as PowerShell 7. A host it cannot read is refused.
    $hostName = $uri.IdnHost
    if ($uri.HostNameType -eq [UriHostNameType]::IPv6) {
        $address = $null
        if (-not [Net.IPAddress]::TryParse($uri.IdnHost.Trim('[', ']'), [ref]$address)) { return $null }
        $hostName = '[' + $address.ToString() + ']'
    }
    $port = if ($uri.IsDefaultPort) { '' } else { ':' + $uri.Port }
    $url = $uri.Scheme + '://' + $hostName + $port + $uri.PathAndQuery + $uri.Fragment
    # One plain command-line argument: printable ASCII, no space, quote or backslash.
    if ($url.Length -gt 2048 -or $url -cnotmatch '^https?://[!#-\[\]-~]+$') { return $null }
    return $url
}

# `gesher-app view-targets`'s answer among the launcher's other output: "view-targets<TAB>
# count<TAB>N", then "view-targets<TAB>app<TAB>PACKAGE" for each. The packages (one array,
# possibly empty), or $null without a count row or when the rows do not add up to it.
function ConvertFrom-ViewTargetsOutput([string[]] $lines) {
    $count = $null
    $apps = [Collections.Generic.List[string]]::new()
    foreach ($line in $lines) {
        if ($line -cmatch '^view-targets\tcount\t([0-9]{1,5})\s*$') { $count = [int]$Matches[1] }
        elseif ($line -cmatch '^view-targets\tapp\t(\S+)\s*$' -and (Test-PanelPackageName $Matches[1]) -and
                -not $apps.Contains($Matches[1])) { $apps.Add($Matches[1]) }
    }
    if ($null -eq $count -or $count -ne $apps.Count) { return $null }
    return ,[string[]]$apps.ToArray()
}

function Read-ViewTargetsResult($result) {
    if ($null -eq $result -or $result.ExitCode -ne 0) { return $null }
    return ConvertFrom-ViewTargetsOutput $result.Lines
}

# The arguments of `view-targets URL`, or of `view PACKAGE URL` with a package; $null when
# either is not one the commands take.
function Get-PanelViewArguments([string] $url, [string] $pkg = $null) {
    if (-not $url -or (ConvertTo-PanelViewUrl $url) -cne $url) { return $null }
    if (-not $pkg) { return ,[string[]]@($url) }
    if (-not (Test-PanelPackageName $pkg)) { return $null }
    return ,[string[]]@($pkg, $url)
}

# The dialog: the link box, the apps that open it and Open. The device is asked in the
# background (Start-PanelSpecialAccess), one question at a time; the dialog closes once
# the chosen app has the link, and says plainly when no app opens it or something failed.
function Show-OpenLinkDialog([string] $initialUrl = '', [System.Windows.Window] $OwnerWindow = $null) {
    [xml]$dialogXaml = @"
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Width="540" SizeToContent="Height"
        WindowStartupLocation="CenterOwner"
        ResizeMode="NoResize"
        ShowInTaskbar="False"
        WindowStyle="None"
        AllowsTransparency="True"
        FlowDirection="$flowDirection"
        FontFamily="Segoe UI Variable, Segoe UI, Tahoma, Arial"
        Background="Transparent">
    <Window.Resources>
        <Style TargetType="Button">
            <Setter Property="Padding" Value="18,10"/>
            <Setter Property="FontSize" Value="13"/>
            <Setter Property="FontWeight" Value="SemiBold"/>
            <Setter Property="Cursor" Value="Hand"/>
            <Setter Property="MinHeight" Value="40"/>
            <Setter Property="BorderThickness" Value="1"/>
            <Setter Property="BorderBrush" Value="#C4C6D0"/>
            <Setter Property="Background" Value="#EEF1F8"/>
            <Setter Property="Foreground" Value="#415F91"/>
            <Setter Property="Template">
                <Setter.Value>
                    <ControlTemplate TargetType="Button">
                        <Border Name="Chrome" Background="{TemplateBinding Background}"
                                BorderBrush="{TemplateBinding BorderBrush}"
                                BorderThickness="{TemplateBinding BorderThickness}"
                                CornerRadius="22"
                                Padding="{TemplateBinding Padding}">
                            <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center" RecognizesAccessKey="True"/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property="IsEnabled" Value="False">
                                <Setter TargetName="Chrome" Property="Opacity" Value="0.45"/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>
    <Border Padding="30" Background="#F7F8FF" CornerRadius="30" Margin="14"
            BorderBrush="#E4E7F0" BorderThickness="1">
        <Border.Effect>
            <DropShadowEffect Color="#273246" BlurRadius="26" ShadowDepth="7" Opacity="0.24"/>
        </Border.Effect>
        <StackPanel>
            <TextBlock Name="DialogHeading" FontSize="22" FontWeight="SemiBold" Foreground="#191C20" TextWrapping="Wrap"/>
            <TextBlock Name="DialogDetail" FontSize="12" Foreground="#44474E" TextWrapping="Wrap" Margin="0,10,0,14"/>
            <Grid>
                <Grid.ColumnDefinitions>
                    <ColumnDefinition Width="*"/>
                    <ColumnDefinition Width="Auto"/>
                </Grid.ColumnDefinitions>
                <TextBox Name="LinkUrl" Grid.Column="0" Padding="10,9" Background="#EEF1F8" BorderBrush="#C4C6D0"
                         VerticalContentAlignment="Center" FlowDirection="LeftToRight" MaxLength="4096"/>
                <Button Name="BtnFind" Grid.Column="1" MinWidth="85" Margin="8,0,0,0"/>
            </Grid>
            <TextBlock Name="LinkStatus" FontSize="12" Foreground="#44474E" TextWrapping="Wrap" Margin="0,10,0,0" Visibility="Collapsed"/>
            <TextBlock Name="LinkError" FontSize="12" Foreground="#BA1A1A" TextWrapping="Wrap" Margin="0,10,0,0" Visibility="Collapsed"/>
            <ScrollViewer Name="LinkAppsScroll" MaxHeight="260" VerticalScrollBarVisibility="Auto" Margin="0,6,0,0" Visibility="Collapsed">
                <StackPanel Name="LinkApps"/>
            </ScrollViewer>
            <TextBlock Name="LinkNote" FontSize="11" Foreground="#74777F" TextWrapping="Wrap" Margin="0,12,0,0"/>
            <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" Margin="0,20,0,0">
                <Button Name="BtnCancel" IsCancel="True" MinWidth="85" Margin="0,0,8,0"/>
                <Button Name="BtnOpen" MinWidth="85" IsEnabled="False" Background="#415F91" BorderBrush="#415F91" Foreground="#FFFFFF"/>
            </StackPanel>
        </StackPanel>
    </Border>
</Window>
"@
    $dialog = [System.Windows.Markup.XamlReader]::Load([System.Xml.XmlNodeReader]::new($dialogXaml))
    $heading = Get-GesherText 'cp_open_link_title'
    $dialog.Title = $heading
    $dialog.FindName('DialogHeading').Text = $heading
    $dialog.FindName('DialogDetail').Text = Get-GesherText 'cp_open_link_intro'
    $dialog.FindName('LinkNote').Text = Get-GesherText 'cp_open_link_note'
    $box = $dialog.FindName('LinkUrl')
    $find = $dialog.FindName('BtnFind')
    $open = $dialog.FindName('BtnOpen')
    $status = $dialog.FindName('LinkStatus')
    $errorText = $dialog.FindName('LinkError')
    $appsScroll = $dialog.FindName('LinkAppsScroll')
    $appsList = $dialog.FindName('LinkApps')
    $find.Content = Get-GesherText 'cp_open_link_find'
    $open.Content = Get-GesherText 'cp_open_link_open'
    $dialog.FindName('BtnCancel').Content = Get-GesherText 'cp_app_info_close'
    [System.Windows.Automation.AutomationProperties]::SetName($box, (Get-GesherText 'cp_open_link_title'))
    if ($initialUrl) { $box.Text = $initialUrl }
    $dialog.Owner = if ($OwnerWindow) { $OwnerWindow } else { $window }
    if ($window -and $window.Icon) { $dialog.Icon = $window.Icon }
    # Url: the link the listed apps were found for; Query and Open: the background work.
    $state = @{ Url = $null; Query = $null; Open = $null; Opening = $null; Closed = $false }
    $showStatus = {
        param([string] $text)
        $status.Text = $text
        $status.Visibility = if ($text) { 'Visible' } else { 'Collapsed' }
    }
    $showError = {
        param([string] $text)
        $errorText.Text = $text
        $errorText.Visibility = if ($text) { 'Visible' } else { 'Collapsed' }
    }
    $setBusy = {
        param([bool] $busy)
        $box.IsReadOnly = $busy
        $find.IsEnabled = -not $busy
        $appsList.IsEnabled = -not $busy
        $open.IsEnabled = -not $busy -and [bool](@($appsList.Children) | Where-Object { $_.IsChecked })
    }
    # The listed apps belong to the link they were found for: another link starts over.
    $clearApps = {
        $state.Url = $null
        $appsList.Children.Clear()
        $appsScroll.Visibility = 'Collapsed'
        $open.IsEnabled = $false
    }
    $findApps = {
        if ($state.Closed -or $state.Query -or $state.Open) { return }
        & $clearApps
        & $showError ''
        & $showStatus ''
        $url = ConvertTo-PanelViewUrl $box.Text
        $arguments = if ($url) { Get-PanelViewArguments $url } else { $null }
        if (-not $arguments) {
            & $showError (Get-GesherText 'cp_open_link_invalid')
            [void]$box.Focus()
            return
        }
        try { $state.Query = Start-PanelSpecialAccess $arguments 'view-targets' }
        catch {
            Write-PanelLog "open link: $($_.Exception.Message)"
            & $showError (Get-GesherText 'cp_open_link_unavailable')
            return
        }
        $state.Url = $url
        & $showStatus (Get-GesherText 'cp_open_link_loading')
        & $setBusy $true
    }
    $render = {
        param([string[]] $apps)
        & $showStatus ''
        if ($apps.Count -eq 0) {
            $state.Url = $null
            & $showStatus (Get-GesherText 'cp_open_link_none')
            return
        }
        & $showStatus (Get-GesherText 'cp_open_link_choose')
        $items = foreach ($pkg in $apps) {
            $item = @($script:ViewState.AppItems) | Where-Object { $_ -and $_.Package -ceq $pkg } | Select-Object -First 1
            [PSCustomObject]@{
                Package = $pkg
                Label = $(if ($item -and $item.Label) { [string]$item.Label } else { $pkg })
                Icon = $(if ($item -and $item.PSObject.Properties['IconImage']) { $item.IconImage } else { $null })
            }
        }
        foreach ($entry in @($items | Sort-Object -Property Label, Package)) {
            $choice = [System.Windows.Controls.RadioButton]::new()
            $choice.GroupName = 'OpenLinkApp'
            $choice.Tag = $entry.Package
            $choice.Margin = [System.Windows.Thickness]::new(0, 4, 0, 4)
            $choice.VerticalContentAlignment = 'Center'
            $row = [System.Windows.Controls.StackPanel]::new()
            $row.Orientation = 'Horizontal'
            if ($entry.Icon) {
                $image = [System.Windows.Controls.Image]::new()
                $image.Source = $entry.Icon
                $image.Width = 28; $image.Height = 28
                $image.Margin = [System.Windows.Thickness]::new(4, 0, 8, 0)
                [void]$row.Children.Add($image)
            }
            $text = [System.Windows.Controls.StackPanel]::new()
            $name = [System.Windows.Controls.TextBlock]::new()
            $name.Text = $entry.Label
            $name.FontSize = 13
            $name.FontWeight = [System.Windows.FontWeights]::SemiBold
            [void]$text.Children.Add($name)
            if ($entry.Label -cne $entry.Package) {
                $package = [System.Windows.Controls.TextBlock]::new()
                $package.Text = $entry.Package
                $package.FontSize = 11
                $package.Opacity = 0.75
                $package.FlowDirection = [System.Windows.FlowDirection]::LeftToRight
                $package.HorizontalAlignment = if ($dialog.FlowDirection -eq [System.Windows.FlowDirection]::RightToLeft) { 'Right' } else { 'Left' }
                [void]$text.Children.Add($package)
            }
            [void]$row.Children.Add($text)
            $choice.Content = $row
            $choice.Add_Checked({ if (-not $state.Query -and -not $state.Open) { $open.IsEnabled = $true } })
            [void]$appsList.Children.Add($choice)
        }
        # One app: it is the answer; several: the user chooses, as Android's chooser asks.
        if ($appsList.Children.Count -eq 1) { $appsList.Children[0].IsChecked = $true }
        $appsScroll.Visibility = 'Visible'
    }
    $find.Add_Click({ & $findApps })
    $box.Add_KeyDown({
        param($sender, $e)
        if ($e.Key -eq [System.Windows.Input.Key]::Enter) { $e.Handled = $true; & $findApps }
    })
    $box.Add_TextChanged({
        if ($state.Query -or $state.Open) { return }
        if (-not $state.Url -or (ConvertTo-PanelViewUrl $box.Text) -cne $state.Url) {
            & $clearApps
            & $showStatus ''
            & $showError ''
        }
    })
    $open.Add_Click({
        if ($state.Closed -or $state.Query -or $state.Open -or -not $state.Url) { return }
        $chosen = @($appsList.Children) | Where-Object { $_.IsChecked } | Select-Object -First 1
        if (-not $chosen) { return }
        $pkg = [string]$chosen.Tag
        $arguments = Get-PanelViewArguments $state.Url $pkg
        if (-not $arguments) { return }
        $label = Get-PanelAppLabel $pkg
        & $showError ''
        try { $state.Open = Start-PanelSpecialAccess $arguments 'view' }
        catch {
            Write-PanelLog "open link: $($_.Exception.Message)"
            & $showError (Get-GesherText 'cp_open_link_failed' @($label))
            return
        }
        $state.Opening = $label
        & $showStatus (Get-GesherText 'cp_open_link_opening' @($label))
        & $setBusy $true
    })
    $timer = [System.Windows.Threading.DispatcherTimer]::new()
    $timer.Interval = [TimeSpan]::FromMilliseconds(100)
    $timer.Add_Tick({
        if ($state.Closed) { return }
        try {
            if ($state.Query -and (Test-PanelSpecialAccessDone $state.Query)) {
                $apps = Read-ViewTargetsResult (Receive-PanelSpecialAccess $state.Query)
                $state.Query = $null
                if ($null -eq $apps) {
                    & $clearApps
                    & $showStatus ''
                    & $showError (Get-GesherText 'cp_open_link_unavailable')
                } else { & $render $apps }
                & $setBusy $false
            }
            if ($state.Open -and (Test-PanelSpecialAccessDone $state.Open)) {
                $result = Receive-PanelSpecialAccess $state.Open
                $state.Open = $null
                if ($result -and $result.ExitCode -eq 0) {
                    # The app has the link: nothing is left to do here.
                    $state.Closed = $true
                    $timer.Stop()
                    $dialog.Close()
                    return
                }
                & $showStatus (Get-GesherText 'cp_open_link_choose')
                & $showError (Get-GesherText 'cp_open_link_failed' @($state.Opening))
                $state.Opening = $null
                & $setBusy $false
            }
        } catch {
            # A failure here must not leave the dialog waiting forever or end the panel.
            Write-PanelLog "open link dialog: $($_.Exception.Message)"
            $state.Query = $null
            $state.Open = $null
            $state.Opening = $null
            & $clearApps
            & $showStatus ''
            & $showError (Get-GesherText 'cp_open_link_unavailable')
            & $setBusy $false
        }
    })
    $dialog.Add_ContentRendered({ [void]$box.Focus(); $box.SelectAll() })
    $dialog.Add_Loaded({ if (-not $state.Closed) { $timer.Start() } })
    $dialog.Add_Closed({
        $state.Closed = $true
        $timer.Stop()
        # Answers still running are disposed by the live timer once they finish.
        if ($state.Query) { $script:OrphanSpecialAccessWorkers.Add($state.Query); $state.Query = $null }
        if ($state.Open) { $script:OrphanSpecialAccessWorkers.Add($state.Open); $state.Open = $null }
    })
    $null = $dialog.ShowDialog()
}
