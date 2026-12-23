# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The confirmation and message dialogs and the device administrator controls they host.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

function Initialize-PanelDeviceAdminControls($dialog, [string] $pkg) {
    if (-not (Test-PanelPackageName $pkg)) { return }
    $button = $dialog.FindName('BtnRevokeAdmin')
    $status = $dialog.FindName('AdminStatus')
    $button.Content = Get-GesherText 'cp_admin_revoke'
    $state = @{ Worker = $null; Revoking = $false; Closed = $false }
    $orphanWorkers = $script:OrphanSpecialAccessWorkers
    # GetNewClosure owns a dynamic module. Bind the panel's commands before
    # entering it so callbacks retain the script's helpers for -Command callers.
    $startWorker = Get-Command Start-PanelSpecialAccess
    $workerDone = Get-Command Test-PanelSpecialAccessDone
    $receiveWorker = Get-Command Receive-PanelSpecialAccess
    $uiText = Get-Command Get-GesherText
    $panelLog = Get-Command Write-PanelLog
    $timer = [System.Windows.Threading.DispatcherTimer]::new()
    $timer.Interval = [TimeSpan]::FromMilliseconds(100)
    $timer.Add_Tick({
        if ($state.Closed -or -not $state.Worker -or -not (& $workerDone $state.Worker)) { return }
        $result = & $receiveWorker $state.Worker
        $state.Worker = $null
        $answer = @($result.Lines | Where-Object { $_ -cmatch '^device-admin\t(active|inactive)$' })
        if ($result.ExitCode -eq 0 -and $answer.Count -eq 1) {
            $active = $answer[0] -ceq "device-admin`tactive"
            $button.Visibility = if ($active) { 'Visible' } else { 'Collapsed' }
            $button.IsEnabled = $active
            $status.Visibility = 'Collapsed'
            if ($state.Revoking -and $active) {
                $status.Text = & $uiText 'cp_admin_failed'
                $status.Visibility = 'Visible'
            }
        } elseif ($result.ExitCode -ne 4 -and $result.ExitCode -ne 3) {
            $button.IsEnabled = $true
            $status.Text = & $uiText 'cp_admin_failed'
            $status.Visibility = 'Visible'
        }
        $state.Revoking = $false
    }.GetNewClosure())
    $button.Add_Click({
        if ($state.Worker -or $state.Closed) { return }
        $button.IsEnabled = $false
        $status.Visibility = 'Collapsed'
        try {
            $state.Worker = & $startWorker @($pkg, 'revoke') 'device-admin'
            $state.Revoking = $true
        } catch {
            $button.IsEnabled = $true
            $status.Text = & $uiText 'cp_admin_failed'
            $status.Visibility = 'Visible'
        }
    }.GetNewClosure())
    $dialog.Add_Loaded({
        try { $state.Worker = & $startWorker @($pkg) 'device-admin'; $timer.Start() }
        catch { & $panelLog "device admin: $($_.Exception.Message)" }
    }.GetNewClosure())
    $dialog.Add_Closed({
        $state.Closed = $true
        $timer.Stop()
        if ($state.Worker) { $orphanWorkers.Add($state.Worker); $state.Worker = $null }
    }.GetNewClosure())
}

function Show-ModernConfirmDialog {
    param(
        [Parameter(Mandatory)] [string] $Title,
        [Parameter(Mandatory)] [string] $Message,
        [string] $Detail = $null,
        [string] $ConfirmText = (Get-GesherText 'cp_btn_uninstall'),
        [string] $CancelText = (Get-GesherText 'cp_update_cancel'),
        [switch] $IsDanger,
        [switch] $IsWarning,
        $IconImage = $null,
        [string] $SubTitle = $null,
        # Enter closes instead of confirming: for a dialog another app raised (App info),
        # where the user may be typing elsewhere when it takes the focus.
        [switch] $CancelIsDefault,
        # App info: the package whose special access switches load in the background.
        [string] $SpecialAccessPackage = $null,
        # Runtime permissions requested by the app, queried and changed through GesherService.
        [string] $RuntimePermissionPackage = $null,
        # App details can host settings controls without offering an approving action.
        [switch] $CloseOnly,
        # A second answer beside the confirmation (Settings > Device > NFC reader: "Not NFC").
        # With it, the result is 'confirm', 'alternative' or $null (cancelled or closed).
        [string] $AlternativeText = $null,
        [System.Windows.Window] $OwnerWindow = $null
    )

    $badgeBg = if ($IsDanger) { '#FFDAD6' } elseif ($IsWarning) { '#FFF1D1' } else { '#EEF1F8' }
    $badgeFg = if ($IsDanger) { '#BA1A1A' } elseif ($IsWarning) { '#8A4D00' } else { '#44474E' }
    $btnStyle = if ($IsDanger) { 'DangerActionButton' } else { 'DialogPrimaryButton' }

    $dialog = New-PanelView 'confirm' @{ PanelFlowDirection = [System.Windows.FlowDirection]$flowDirection; PanelBadgeBackground = [System.Windows.Media.BrushConverter]::new().ConvertFromString($badgeBg) }
    $dialog.Resources['PanelConfirmStyle'] = $dialog.Resources[$btnStyle]
    $work = [System.Windows.SystemParameters]::WorkArea
    $dialog.MaxHeight = [Math]::Min(700.0, $work.Height)
    $dialog.Width = [Math]::Min($dialog.Width, $work.Width)
    $dialog.FindName('AndroidConfirmScroll').MaxHeight = [Math]::Max(60.0, [Math]::Min(430.0, $work.Height - 285.0))
    # Set literal strings after XAML loading: XML attributes normalize newlines
    # and tabs, and XAML can interpret a leading brace as a markup extension.
    $dialog.Title = $Title
    $dialog.FindName('DialogTitle').Text = $Title
    $dialog.FindName('DialogMessage').Text = $Message
    $dialog.FindName('BtnConfirm').Content = $ConfirmText
    $dialog.FindName('BtnCancel').Content = $CancelText
    if ($SubTitle) {
        $dialog.FindName('DialogSubTitle').Text = $SubTitle
        $dialog.FindName('DialogSubTitle').Visibility = 'Visible'
    }
    if ($Detail) {
        $dialog.FindName('DialogDetail').Text = $Detail
        $dialog.FindName('DialogDetail').Visibility = 'Visible'
    }
    $dialog.Owner = if ($OwnerWindow) { $OwnerWindow } else { $window }
    if ($window.Icon) { $dialog.Icon = $window.Icon }

    if ($SpecialAccessPackage) {
        Initialize-PanelDeviceAdminControls $dialog $SpecialAccessPackage
        # The switches load and change in background runspaces; a timer of the dialog takes
        # their answers on the UI thread. A switch is disabled while its change is pending.
        $accessState = @{ Query = $null; Pending = @{}; Closed = $false }
        $switchPanel = $dialog.FindName('SwitchPanel')
        $switchStatus = $dialog.FindName('SwitchStatus')
        $switchError = $dialog.FindName('SwitchError')
        $switchList = $dialog.FindName('SwitchList')
        $switchPanel.Visibility = 'Visible'
        $dialog.FindName('SwitchTitle').Text = Get-GesherText 'cp_access_title'
        $switchStatus.Text = Get-GesherText 'cp_access_loading'
        $switchStatus.Visibility = 'Visible'
        $accessTimer = [System.Windows.Threading.DispatcherTimer]::new()
        $accessTimer.Interval = [TimeSpan]::FromMilliseconds(100)
        $accessTimer.Add_Tick({
            if ($accessState.Closed) { return }
            try {
            if ($accessState.Query -and (Test-PanelSpecialAccessDone $accessState.Query)) {
                $switches = Read-AppSpecialAccessResult (Receive-PanelSpecialAccess $accessState.Query)
                $accessState.Query = $null
                $switchStatus.Visibility = 'Collapsed'
                if ($null -eq $switches) {
                    $switchError.Text = Get-GesherText 'cp_access_unavailable'
                    $switchError.Visibility = 'Visible'
                } elseif (@($switches).Count -eq 0) {
                    $switchPanel.Visibility = 'Collapsed'
                } else {
                    foreach ($item in @($switches)) {
                        $box = [System.Windows.Controls.CheckBox]::new()
                        $labelText = Get-GesherText $script:SpecialAccessLabels[[string]$item.Op]
                        $box.Tag = [string]$item.Op
                        $box.IsChecked = [bool]$item.Allowed
                        $box.Margin = [System.Windows.Thickness]::new(0, 2, 0, 2)
                        $box.FontSize = 13
                        if ($item.Fixed) {
                            # The device would answer allowed whatever the switch says.
                            $box.Content = Get-GesherText 'cp_access_fixed' @($labelText)
                            $box.IsEnabled = $false
                        } else {
                            $box.Content = $labelText
                            $box.Add_Click({
                                param($sender, $e)
                                $op = [string]$sender.Tag
                                $wanted = [bool]$sender.IsChecked
                                $switchError.Visibility = 'Collapsed'
                                if ($accessState.Pending.ContainsKey($op)) { $sender.IsChecked = -not $wanted; return }
                                $sender.IsEnabled = $false
                                try {
                                    $arguments = @($SpecialAccessPackage, $op, $(if ($wanted) { 'allow' } else { 'deny' }))
                                    if ($op -ceq 'android:request_install_packages' -and $script:SettingsVisitVisible -and $script:ShowingTokens.Count) {
                                        $arguments += @(Get-PanelVisitIdentity)
                                        $arguments += @($script:ShowingTokens | Select-Object -Last 32)
                                    }
                                    $worker = Start-PanelSpecialAccess $arguments
                                    $accessState.Pending[$op] = @{ Worker = $worker; Box = $sender; Wanted = $wanted }
                                } catch {
                                    $sender.IsEnabled = $true
                                    $sender.IsChecked = -not $wanted
                                    $switchError.Text = Get-GesherText 'cp_access_failed' @([string]$sender.Content)
                                    $switchError.Visibility = 'Visible'
                                }
                            })
                        }
                        [void]$switchList.Children.Add($box)
                    }
                }
            }
            foreach ($op in @($accessState.Pending.Keys)) {
                $change = $accessState.Pending[$op]
                if (-not (Test-PanelSpecialAccessDone $change.Worker)) { continue }
                $accessState.Pending.Remove($op)
                $state = Read-SetSpecialAccessResult (Receive-PanelSpecialAccess $change.Worker) $op
                $change.Box.IsEnabled = $true
                if ($null -eq $state) {
                    $change.Box.IsChecked = -not $change.Wanted
                    $switchError.Text = Get-GesherText 'cp_access_failed' @([string]$change.Box.Content)
                    $switchError.Visibility = 'Visible'
                } else {
                    # What the device answers, not what was asked.
                    $change.Box.IsChecked = [bool]$state
                }
            }
            } catch {
                # A failure here must not leave the dialog loading forever or end the panel.
                Write-PanelLog "special access dialog: $($_.Exception.Message)"
                $switchStatus.Visibility = 'Collapsed'
                $switchError.Text = Get-GesherText 'cp_access_unavailable'
                $switchError.Visibility = 'Visible'
            }
        })
        $dialog.Add_Closed({
            $accessTimer.Stop()
            $accessState.Closed = $true
            # Answers still running are disposed by the live timer once they finish.
            if ($accessState.Query) { $script:OrphanSpecialAccessWorkers.Add($accessState.Query); $accessState.Query = $null }
            $mutations = @($accessState.Pending.Values | ForEach-Object { $_.Worker })
            if ($script:SettingsVisitVisible) { $script:SettingsVisitMutations = $mutations }
            foreach ($mutation in $mutations) { $script:OrphanSpecialAccessWorkers.Add($mutation) }
            $accessState.Pending.Clear()
        })
        # Nothing runs before the dialog is shown: an error before ShowDialog leaves no
        # timer or background query behind.
        $dialog.Add_Loaded({
            if ($accessState.Closed) { return }
            if ($script:ShowingPackage -ceq $SpecialAccessPackage) {
                $script:SettingsVisitVisible = $true
                Send-PanelSettingsShown $script:ShowingTokens.ToArray()
            }
            try { $accessState.Query = Start-PanelSpecialAccess @($SpecialAccessPackage) }
            catch {
                Write-PanelLog "special access: $($_.Exception.Message)"
                $switchStatus.Visibility = 'Collapsed'
                $switchError.Text = Get-GesherText 'cp_access_unavailable'
                $switchError.Visibility = 'Visible'
                return
            }
            $accessTimer.Start()
        })
    }


    if ($RuntimePermissionPackage) {
        $runtimePackage = [string]$RuntimePermissionPackage
        $runtimePanel = $dialog.FindName('RuntimePermissionPanel')
        $runtimeStatus = $dialog.FindName('RuntimePermissionStatus')
        $runtimeList = $dialog.FindName('RuntimePermissionList')
        $runtimeError = $dialog.FindName('RuntimePermissionError')
        $runtimePanel.Visibility = 'Visible'
        $dialog.FindName('RuntimePermissionTitle').Text = if (($flowDirection.ToString() -eq 'RightToLeft')) { 'הרשאות יישום' } else { 'App permissions' }
        $runtimeStatus.Text = Get-GesherText 'cp_access_loading'
        $runtimeStatus.Visibility = 'Visible'
        $runtimeState = @{ Query = $null; Pending = @{}; Closed = $false }
        $runtimeTimer = [System.Windows.Threading.DispatcherTimer]::new()
        $runtimeTimer.Interval = [TimeSpan]::FromMilliseconds(100)
        $runtimeTimer.Add_Tick({
            if ($runtimeState.Closed) { return }
            try {
                if ($runtimeState.Query -and (Test-PanelSpecialAccessDone $runtimeState.Query)) {
                    $items = Read-AppRuntimePermissionsResult (Receive-PanelSpecialAccess $runtimeState.Query)
                    $runtimeState.Query = $null
                    $runtimeStatus.Visibility = 'Collapsed'
                    if ($null -eq $items) {
                        $runtimeError.Text = Get-GesherText 'cp_access_unavailable'
                        $runtimeError.Visibility = 'Visible'
                    } elseif (@($items).Count -eq 0) {
                        $runtimeStatus.Text = if (($flowDirection.ToString() -eq 'RightToLeft')) { 'לא נמצאו הרשאות זמן-ריצה שהיישום מבקש.' } else { 'This app has no requested runtime permissions.' }
                        $runtimeStatus.Visibility = 'Visible'
                    } else {
                        $runtimeList.Children.Clear()
                        $lastGroup = ''
                        foreach ($item in @($items | Sort-Object Group, Permission)) {
                            if ($item.Group -and $item.Group -cne $lastGroup) {
                                $lastGroup = [string]$item.Group
                                $heading = [System.Windows.Controls.TextBlock]::new()
                                $heading.Text = Get-PanelRuntimePermissionGroupLabel $lastGroup ($flowDirection.ToString() -eq 'RightToLeft')
                                $heading.FontSize = 12
                                $heading.FontWeight = [System.Windows.FontWeights]::SemiBold
                                $heading.Foreground = [System.Windows.Media.Brushes]::SlateGray
                                $heading.Margin = [System.Windows.Thickness]::new(0,9,0,2)
                                $runtimeList.Children.Add($heading) | Out-Null
                            }
                            $label = Get-PanelRuntimePermissionLabel $item.Permission ($flowDirection.ToString() -eq 'RightToLeft')
                            if ($item.Editable) {
                                $box = [System.Windows.Controls.CheckBox]::new()
                                $box.Content = $label
                                $box.Tag = [string]$item.Permission
                                $box.ToolTip = [string]$item.Permission
                                $box.IsChecked = [bool]$item.Granted
                                $box.Margin = [System.Windows.Thickness]::new(0,3,0,3)
                                $box.MinHeight = 30
                                $box.Add_Click({
                                    param($sender, $eventArgs)
                                    $permission = [string]$sender.Tag
                                    $wanted = [bool]$sender.IsChecked
                                    if ($runtimeState.Pending.ContainsKey($permission)) { $sender.IsChecked = -not $wanted; return }
                                    $sender.IsEnabled = $false
                                    try {
                                        if ($permission -cnotmatch '\A[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)+\z') {
                                            throw 'Invalid runtime permission identifier'
                                        }
                                        $worker = Start-PanelSpecialAccess @($runtimePackage, $permission, $(if ($wanted) { 'allow' } else { 'deny' })) 'runtime-permissions'
                                        $runtimeState.Pending[$permission] = @{ Worker = $worker; Box = $sender; Wanted = $wanted }
                                    } catch {
                                        $sender.IsEnabled = $true
                                        $sender.IsChecked = -not $wanted
                                        $runtimeError.Text = if (($flowDirection.ToString() -eq 'RightToLeft')) { 'שמירת ההרשאה נכשלה.' } else { 'Could not update this permission.' }
                                        $runtimeError.Visibility = 'Visible'
                                    }
                                }.GetNewClosure())
                                $runtimeList.Children.Add($box) | Out-Null
                            } else {
                                $row = [System.Windows.Controls.TextBlock]::new()
                                $row.Text = "$label — " + $(if ($item.Granted) { if (($flowDirection.ToString() -eq 'RightToLeft')) { 'מופעלת' } else { 'Granted' } } else { if (($flowDirection.ToString() -eq 'RightToLeft')) { 'לא מופעלת' } else { 'Not granted' } })
                                $row.ToolTip = [string]$item.Permission
                                $row.Foreground = [System.Windows.Media.Brushes]::SlateGray
                                $row.Margin = [System.Windows.Thickness]::new(0,3,0,3)
                                $runtimeList.Children.Add($row) | Out-Null
                            }
                        }
                    }
                }
                foreach ($permission in @($runtimeState.Pending.Keys)) {
                    $change = $runtimeState.Pending[$permission]
                    if (-not (Test-PanelSpecialAccessDone $change.Worker)) { continue }
                    $runtimeState.Pending.Remove($permission)
                    $granted = Read-SetRuntimePermissionResult (Receive-PanelSpecialAccess $change.Worker) $permission
                    $change.Box.IsEnabled = $true
                    if ($null -eq $granted) {
                        $change.Box.IsChecked = -not $change.Wanted
                        $runtimeError.Text = if (($flowDirection.ToString() -eq 'RightToLeft')) { 'לא ניתן לעדכן את ההרשאה.' } else { 'The permission could not be updated.' }
                        $runtimeError.Visibility = 'Visible'
                    } else {
                        $change.Box.IsChecked = [bool]$granted
                        $runtimeError.Visibility = 'Collapsed'
                    }
                }
            } catch {
                Write-PanelLog "runtime permission dialog: $($_.Exception.Message)"
                $runtimeError.Text = Get-GesherText 'cp_access_unavailable'
                $runtimeError.Visibility = 'Visible'
            }
        }.GetNewClosure())
        $dialog.Add_Loaded({
            try {
                $runtimeState.Query = Start-PanelSpecialAccess @($runtimePackage) 'runtime-permissions'
                $runtimeTimer.Start()
            } catch {
                $runtimeStatus.Visibility = 'Collapsed'
                $runtimeError.Text = Get-GesherText 'cp_access_unavailable'
                $runtimeError.Visibility = 'Visible'
            }
        }.GetNewClosure())
        $dialog.Add_Closed({
            $runtimeState.Closed = $true
            $runtimeTimer.Stop()
            if ($runtimeState.Query) { $script:OrphanSpecialAccessWorkers.Add($runtimeState.Query); $runtimeState.Query = $null }
            foreach ($change in @($runtimeState.Pending.Values)) { $script:OrphanSpecialAccessWorkers.Add($change.Worker) }
            $runtimeState.Pending.Clear()
        }.GetNewClosure())
    }

    $btnConfirm = $dialog.FindName('BtnConfirm')
    $iconContainer = $dialog.FindName('IconContainer')
    $appIconImage = $dialog.FindName('AppIconImage')
    $choice = @{ Alternative = $false }
    if ($AlternativeText) {
        $btnAlternative = $dialog.FindName('BtnAlternative')
        $btnAlternative.Content = $AlternativeText
        $btnAlternative.Visibility = 'Visible'
        $dialog.FindName('AlternativeSpacing').Visibility = 'Visible'
        $btnAlternative.Add_Click({
            $choice.Alternative = $true
            $dialog.DialogResult = $true
            $dialog.Close()
        })
    }

    if ($IconImage) {
        $appIconImage.Source = $IconImage
        $appIconImage.Visibility = [System.Windows.Visibility]::Visible
        $iconContainer.Background = [System.Windows.Media.BrushConverter]::new().ConvertFromString('#EEF1F8')
    } else {
        $iconText = [System.Windows.Controls.TextBlock]::new()
        $iconText.Text = if ($IsDanger) { [char]0x2716 } elseif ($IsWarning) { [char]0x26A0 } else { [char]0x2139 }
        $iconText.FontSize = 18
        $iconText.FontWeight = [System.Windows.FontWeights]::Bold
        $iconText.Foreground = [System.Windows.Media.BrushConverter]::new().ConvertFromString($badgeFg)
        $iconText.HorizontalAlignment = [System.Windows.HorizontalAlignment]::Center
        $iconText.VerticalAlignment = [System.Windows.VerticalAlignment]::Center
        $iconContainer.Child = $iconText
    }

    if ($CloseOnly) {
        $btnConfirm.Visibility = 'Collapsed'
        $btnConfirm.IsEnabled = $false
    } else {
        $btnConfirm.Add_Click({
            $dialog.DialogResult = $true
            $dialog.Close()
        })
    }
    if ($CancelIsDefault -or $CloseOnly) {
        $btnCancel = $dialog.FindName('BtnCancel')
        $btnConfirm.IsDefault = $false
        $btnCancel.IsDefault = $true
        $dialog.Add_ContentRendered({ $null = $btnCancel.Focus() })
    }

    $confirmed = $dialog.ShowDialog() -eq $true
    if ($AlternativeText) {
        if (-not $confirmed) { return $null }
        return $(if ($choice.Alternative) { 'alternative' } else { 'confirm' })
    }
    return (-not $CloseOnly -and $confirmed)
}

function Show-UninstallConfirmDialog([string] $pkg, [string] $label = $pkg, $iconImage = $null) {
    $subTitle = if ($label -ne $pkg) { $pkg } else { $null }
    return Show-ModernConfirmDialog `
        -Title (Get-GesherText 'cp_uninstall_title') `
        -SubTitle $subTitle `
        -Message (Get-GesherText 'cp_uninstall_confirm' @($label)) `
        -Detail (Get-GesherText 'cp_uninstall_detail') `
        -ConfirmText (Get-GesherText 'cp_btn_uninstall') `
        -CancelText (Get-GesherText 'cp_update_cancel') `
        -IsDanger `
        -IconImage $iconImage
}

function Show-ModernMessageDialog {
    param(
        [Parameter(Mandatory)] [string] $Title,
        [Parameter(Mandatory)] [string] $Message,
        [bool] $IsError = $false,
        # A start refused access: offer Repair permissions. The dialog then
        # returns whether the user chose it (gesher-panel-repair.ps1 runs it).
        [switch] $OfferPermissionRepair,
        # A start found two copies of the data: offer Choose data, the same way
        # (gesher-panel-data-conflict.ps1).
        [switch] $OfferDataConflict
    )

    $badgeBg = if ($IsError) { '#FFDAD6' } else { '#D8E9FF' }
    $badgeFg = if ($IsError) { '#BA1A1A' } else { '#415F91' }

    $dialog = New-PanelView 'message' @{ PanelFlowDirection = [System.Windows.FlowDirection]$flowDirection; PanelBadgeBackground = [System.Windows.Media.BrushConverter]::new().ConvertFromString($badgeBg); PanelBadgeForeground = [System.Windows.Media.BrushConverter]::new().ConvertFromString($badgeFg); PanelMessageSymbol = $(if ($IsError) { '!' } else { 'i' }) }
    $work = [System.Windows.SystemParameters]::WorkArea
    $dialog.Width = [Math]::Min($dialog.Width, $work.Width)
    $dialog.FindName('DialogMessageScroll').MaxHeight = [Math]::Max(60.0, [Math]::Min(480.0, $work.Height - 180.0))
    $dialog.Title = $Title
    $dialog.FindName('DialogMessage').Text = $Message
    $dialog.FindName('BtnOk').Content = Get-GesherText 'cp_dialog_ok'
    $diagnostics = $dialog.FindName('BtnDiagnostics')
    if ($IsError) {
        $diagnostics.Visibility = 'Visible'
        $diagnostics.Content = Get-GesherText 'cp_btn_export_logs'
        $diagnostics.Add_Click({ Start-PanelDiagnostics 'Export' })
    }
    $choice = @{ Repair = $false }
    if ($OfferPermissionRepair -or $OfferDataConflict) {
        $repair = $dialog.FindName('BtnRepair')
        $repair.Visibility = 'Visible'
        $repair.Content = Get-GesherText $(if ($OfferDataConflict) { 'cp_btn_choose_data' } else { 'cp_btn_repair_permissions' })
        $repair.Add_Click({ $choice.Repair = $true; $dialog.Close() })
    }
    $dialog.Owner = $window
    if ($window.Icon) { $dialog.Icon = $window.Icon }
    $btnOk = $dialog.FindName('BtnOk')
    $btnOk.Add_Click({ $dialog.Close() })
    $dialog.ShowDialog() | Out-Null
    if ($OfferPermissionRepair -or $OfferDataConflict) { return [bool]$choice.Repair }
}
