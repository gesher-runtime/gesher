# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# A real WPF app details page. Only existing, operational Gesher actions appear.
. (Join-Path $here 'gesher-android-appdata.ps1')

# In the Android shell the original App Info body is reparented to the
# Settings content frame. Standalone mode is retained for legacy callers/tests.
function Close-AndroidInlineAppInfo([string] $destination = 'allapps') {
    $visit = $script:InlineAppInfoState
    if (-not $visit) { return }
    $visit.Destination = $destination
    $visit.Frame.Continue = $false
}

function Show-AndroidAppInfoWindow([string]$pkg, [switch]$Inline) {
    if ($pkg -cnotmatch '\A[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)+\z') { return }
    $item = $script:ViewState.AppItems | Where-Object { $_.Package -ceq $pkg } | Select-Object -First 1
    if (-not $item) {
        Refresh-Dashboard
        $item = $script:ViewState.AppItems | Where-Object { $_.Package -ceq $pkg } | Select-Object -First 1
    }
    if (-not $item) { return }
    $dir = Get-GesherAppProfileDirectory $root $pkg
    $info = New-PanelView 'appinfo' @{ PanelFlowDirection = [System.Windows.FlowDirection]$flowDirection }
    if (-not $Inline) { $info.Owner = $window }
    $info.Title = [string]$item.Label
    $info.FindName('AppInfoLabel').Text = [string]$item.Label
    $info.FindName('AppInfoPackage').Text = $pkg
    $info.FindName('AppInfoIcon').Source = $item.IconImage
    $info.FindName('AppInfoLaunch').Visibility = $item.LaunchVisibility
    $separateWindowsBox = $info.FindName('AppInfoSeparateWindows')
    $separateWindowsBox.IsChecked = [bool]$item.SeparateWindows
    $separateWindowsBox.Add_Click({
        if ($script:IsBusy) { $separateWindowsBox.IsChecked = [bool]$item.SeparateWindows; return }
        try {
            Set-AppSeparateWindows $pkg ([bool]$separateWindowsBox.IsChecked)
            $item.SeparateWindows = [bool]$separateWindowsBox.IsChecked
        } catch {
            $separateWindowsBox.IsChecked = [bool]$item.SeparateWindows
            $info.FindName('AppInfoResult').Text = [string]$_.Exception.Message
        }
    })
    $dataText = $info.FindName('AppInfoDataSize')
    $cacheText = $info.FindName('AppInfoCacheSize')
    $resultText = $info.FindName('AppInfoResult')
    $clearButton = $info.FindName('AppInfoClearCache')
    $measure = [Gesher.AppStorage]::MeasureAsync($dir)
    $clear = $null
    $state = @{ Closed = $false }
    $ticker = [System.Windows.Threading.DispatcherTimer]::new()
    $ticker.Interval = [TimeSpan]::FromMilliseconds(150)
    $ticker.Add_Tick({
        if ($state.Closed) { return }
        if ($measure -and $measure.IsCompleted) {
            if ($measure.IsFaulted -or $measure.IsCanceled) {
                $dataText.Text = '—'
                $cacheText.Text = '—'
                $clearButton.IsEnabled = $false
            } else {
                $stats = $measure.Result
                $dataText.Text = Format-GesherDataSize $stats.TotalBytes
                $cacheText.Text = Format-GesherDataSize $stats.CacheBytes
                if ($stats.Limited) { $resultText.Text = Get-GesherText 'android_app_storage_partial' }
            }
            $measure = $null
        }
        if ($clear -and $clear.IsCompleted) {
            $clearButton.IsEnabled = $true
            if ($clear.IsFaulted -or $clear.IsCanceled -or -not $clear.Result) {
                $resultText.Text = Get-GesherText 'android_cache_failed'
            } else {
                $resultText.Text = Get-GesherText 'android_cache_cleared'
            }
            $measure = [Gesher.AppStorage]::MeasureAsync($dir)
            $dataText.Text = '…'
            $cacheText.Text = '…'
            $clear = $null
        }
    })
    $info.FindName('AppInfoBack').Add_Click({
        if ($script:InlineAppInfoState) { Close-AndroidInlineAppInfo }
        else { $info.Close() }
    })
    $info.FindName('AppInfoLaunch').Add_Click({ & $script:OnAppLaunch $pkg })
    $info.FindName('AppInfoUninstall').Add_Click({
        if ($script:IsBusy) { return }
        if ($script:InlineAppInfoState) { Close-AndroidInlineAppInfo }
        else { $info.Close() }
        & $script:OnAppUninstall $pkg
    })
    $info.FindName('AppInfoProxy').Add_Click({
        if ($script:IsBusy) { return }
        & $script:OnAppProxy $pkg
    })
    $info.FindName('AppInfoPermissions').Add_Click({
        if ($script:IsBusy) { return }
        $dialogOwner = if ($Inline) { $window } else { $info }
        Show-AppInfoDialog $pkg -FromList -OwnerWindow $dialogOwner
    })
    $clearButton.Add_Click({
        if ($null -ne $clear -or $script:IsBusy) { return }
        $confirm = Show-ModernConfirmDialog -Title (Get-GesherText 'android_clear_cache') -Message (Get-GesherText 'android_cache_confirm') -ConfirmText (Get-GesherText 'android_clear_cache') -CancelText (Get-GesherText 'android_cancel') -OwnerWindow $(if ($Inline) { $window } else { $info })
        if (-not $confirm) { return }
        $clearButton.IsEnabled = $false
        $resultText.Text = Get-GesherText 'android_app_cache_loading'
        $clear = [Gesher.AppStorage]::ClearCacheAsync($dir)
    })
    $info.Add_Closed({ $state.Closed = $true; $ticker.Stop() })
    $info.Add_Loaded({ $ticker.Start() })
    if (-not $Inline) {
        try { $null = $info.ShowDialog() }
        finally { $ticker.Stop(); $state.Closed = $true }
        return
    }
    $inlineHost = $window.FindName('AndroidInlineAppInfo')
    if (-not $inlineHost) { throw 'Android inline App Info host is unavailable' }
    $frame = [System.Windows.Threading.DispatcherFrame]::new()
    $visit = @{ Frame = $frame; Destination = 'allapps' }
    $body = $info.Content
    try {
        $script:InlineAppInfoState = $visit
        # Reuse the existing App Info layout and its controls, preserving all
        # storage, cache, permissions, proxy, launch and uninstall actions.
        $info.Content = $null
        $body.RowDefinitions[2].Height = [System.Windows.GridLength]::new(0)
        $inlineHost.Resources.MergedDictionaries.Add($info.Resources)
        $inlineHost.Content = $body
        $inlineHost.Visibility = 'Visible'
        $ticker.Start()
        [System.Windows.Threading.Dispatcher]::PushFrame($frame)
    } finally {
        $ticker.Stop()
        $state.Closed = $true
        $inlineHost.Content = $null
        $inlineHost.Visibility = 'Collapsed'
        [void]$inlineHost.Resources.MergedDictionaries.Remove($info.Resources)
        $script:InlineAppInfoState = $null
        if ($window.IsVisible) { Show-AndroidScreen ([string]$visit.Destination) }
    }
}
