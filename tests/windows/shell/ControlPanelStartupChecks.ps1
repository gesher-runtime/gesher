# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Real production refresh/notification functions and the actual managed monitor,
# with a queued owner-thread context instead of WPF. Rendering is an explicit fixture
# boundary. The Windows idle suite additionally exercises the real WPF event order.
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput((Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
foreach ($name in 'Sync-PrivateDesktopState', 'Get-PrivateDeviceStatus', 'Get-PublicAppStamp',
        'Get-FileStamp', 'Get-StateStamp', 'Get-AppFilesStamp', 'Test-PanelMetadataVisible',
        'Request-PanelMetadataRefresh', 'Update-PanelMetadataWatch', 'Refresh-Dashboard',
        'Invoke-PanelMetadataVisibilityChanged', 'Invoke-PanelMetadataActivated', 'Invoke-LiveRefreshTick',
        'Invoke-PanelInitialLoad', 'Show-PanelWindowInFront', 'Write-PanelStartupTiming', 'Write-PanelHelperTiming',
        'Write-PanelLog') {
    $definition = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $false))
    if ($definition.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($definition[0].Extent.Text))
}
# Use the production event subscription's body; do not duplicate its filtering rules.
$handler = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.InvokeMemberExpressionAst] -and
        $node.Member.Value -eq 'add_Changed'
}, $true))
if ($handler.Count -ne 1) { throw 'Expected one production Changed subscription' }
$body = $handler[0].Arguments[0].ScriptBlock.Extent.Text
$changed = [scriptblock]::Create($body.Substring(1, $body.Length - 2))

# Compile the unchanged monitor source without invoking its Windows shell P/Invoke or
# the separately tested on-disk cache. FileSystemWatcher and process observation are real.
$native = Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($PanelPath))) 'gesher-panel-native.ps1'
$nativeAst = [Management.Automation.Language.Parser]::ParseFile($native, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
$sources = @($nativeAst.FindAll({ param($node)
    $node -is [Management.Automation.Language.StringConstantExpressionAst] -and
        $node.Value.Contains('public sealed class PanelChangeMonitor')
}, $true))
if ($sources.Count -ne 1) { throw 'Expected one production monitor source' }
if (-not ('Gesher.PanelChangeMonitor' -as [type])) { Add-Type -TypeDefinition $sources[0].Value }
if (-not ('PanelStartupContext' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Threading;
public sealed class PanelStartupContext : SynchronizationContext {
    readonly Queue<Action> pending = new Queue<Action>();
    public override void Post(SendOrPostCallback callback, object state) {
        lock (pending) { pending.Enqueue(() => callback(state)); }
    }
    public void Drain() {
        for (int i = 0; i < 100; ++i) {
            Action next;
            lock (pending) { if (pending.Count == 0) return; next = pending.Dequeue(); }
            next();
        }
        throw new InvalidOperationException("Unbounded startup notification loop");
    }
}
'@
}

$script:Checks = 0
function Assert-Startup([bool] $okay, [string] $reason) {
    if (-not $okay) { throw $reason }
    $script:Checks++
}
function Get-DeviceStatus { $false }
function Get-MicrogStatus { $false }
function Update-DeviceView { }
function Update-MicrogView { }
function Update-StoreView { }
function Get-InstalledApps {
    $script:Reads++
    if ($script:FailRead) { throw [IO.IOException]::new('fixture read failure') }
    return [IO.File]::ReadAllText($script:PackagesPath)
}
function Update-AppsView($installed, [hashtable] $ReadStamps = $null) {
    # The declared renderer boundary observes its paths before consuming them,
    # as the production parser/renderer do for shortcut and icon metadata.
    foreach ($path in $script:ExtraPaths) { $null = Get-FileStamp $path $ReadStamps }
    $script:Shown = $installed
    $script:ViewState.AppFiles = $script:ExtraPaths
    if ($script:MutateDuringRender) {
        $script:MutateDuringRender = $false
        $before = [IO.File]::GetLastWriteTimeUtc($script:PackagesPath)
        [IO.File]::WriteAllText($script:PackagesPath, 'second')
        [IO.File]::SetLastWriteTimeUtc($script:PackagesPath, $before)
        # Deterministic actual monitor notification while the UI holds its snapshot.
        # An already-exited/nonexistent observed process uses this same Signal path.
        $script:MetadataMonitor.SetProcess(2147483647)
    }
}

$fixture = Join-Path ([IO.Path]::GetTempPath()) ('gesher-panel-startup-' + [guid]::NewGuid().ToString('N'))
$root = Join-Path $fixture 'profile'
# This fixture exercises the ordinary on-disk profile, without a service client.
$here = Join-Path $fixture 'absent-native-client'
$script:PrivateDesktop = $false
$script:PublicShellRoot = Join-Path $root 'public-shell'
$script:PackagesPath = Join-Path $root 'data/system/packages.list'
$script:AppWindowsFile = Join-Path $root 'data/system/app-windows.properties'
$script:ProxyFile = Join-Path $root 'data/system/proxy.properties'
[void][IO.Directory]::CreateDirectory((Split-Path -Parent $script:PackagesPath))
$script:MetadataMonitor = $null
$script:LiveRefreshDebounceMs = 400; $script:LiveRefreshMaximumDelayMs = 2000; $script:LiveRefreshRecoveryMs = 5000
try {
    foreach ($scenario in 'quiet', 'quiet-delayed-first-heartbeat', 'change-during-read', 'new-watch-after-read') {
        [IO.File]::WriteAllText($script:PackagesPath, 'first!')
        $script:Reads = 0; $script:Shown = $null; $script:IsBusy = $false
        $script:MutateDuringRender = ($scenario -eq 'change-during-read')
        $script:ExtraPaths = @()
        if ($scenario -eq 'quiet-delayed-first-heartbeat') {
            $script:ExtraPaths = @((Join-Path $root 'data/data/fixture.app/gesher-shell/shortcut.properties'),
                (Join-Path $root 'data/data/fixture.app/gesher-shell/icon.ico'))
        }
        if ($scenario -eq 'new-watch-after-read') {
            $external = Join-Path $fixture 'external/icon.ico'
            [void][IO.Directory]::CreateDirectory((Split-Path -Parent $external))
            [IO.File]::WriteAllText($external, 'icon')
            $script:ExtraPaths = @($external)
        }
        $window = @{ IsVisible = $false; WindowState = 'Normal' }
        $script:ViewState = @{ AppFiles = @() }
        $script:LiveState = @{ Stamp = $null; AppsStamp = $null; PendingSince = $null; PendingFirst = $null;
            Tick = 0; WasVisible = $false; RecoveryAt = $null }
        $context = [PanelStartupContext]::new()
        $script:MetadataMonitor = [Gesher.PanelChangeMonitor]::new($context)
        $script:MetadataMonitor.add_Changed($changed)
        Refresh-Dashboard
        Assert-Startup ($script:Reads -eq 1) "$scenario repeated the initial read"
        if ($scenario -notlike 'quiet*') {
            Assert-Startup ($null -ne $script:LiveState.PendingSince) "$scenario acknowledged a notification not covered by the rendered snapshot"
        }
        if ($scenario -eq 'change-during-read') {
            Assert-Startup ($script:Shown -ceq 'first!') 'Fixture failed to hold the original snapshot'
            Assert-Startup ((Get-StateStamp) -ceq $script:LiveState.Stamp) 'Fixture did not preserve the recovery stamp'
        }
        $context.Drain()
        $window.IsVisible = $true
        Invoke-PanelMetadataVisibilityChanged
        Invoke-PanelMetadataActivated
        if ($scenario -like 'quiet*') {
            # A slow first WPF show may outlast the recovery deadline. No file
            # changed: discovering the path set must not look like a mutation.
            if ($scenario -eq 'quiet-delayed-first-heartbeat') { $script:LiveState.RecoveryAt = [DateTime]::MinValue }
            Invoke-LiveRefreshTick
            Assert-Startup ($script:Reads -eq 1 -and -not $script:LiveState.PendingSince) 'Quiet first show performed a redundant refresh'
        } else {
            Assert-Startup ($null -ne $script:LiveState.PendingSince) "$scenario lost dirty state during first show"
            $script:LiveState.PendingSince = [DateTime]::UtcNow.AddSeconds(-1)
            Invoke-LiveRefreshTick
            Assert-Startup ($script:Reads -eq 2) "$scenario was not refreshed before periodic recovery"
            if ($scenario -eq 'change-during-read') {
                Assert-Startup ($script:Shown -ceq 'second') 'Concurrent startup change left the view stale'
            }
        }
        $script:MetadataMonitor.Dispose()
        $script:MetadataMonitor = $null
        $context.Drain()
    }

    # The window is shown before its first read: the first ContentRendered brings it to
    # the front once and posts Invoke-PanelInitialLoad (Background priority), which reads
    # once and only then starts the live refresh.
    $top = @($ast.EndBlock.Statements | Where-Object { $_ -isnot [Management.Automation.Language.FunctionDefinitionAst] })
    Assert-Startup (@($top | Where-Object {
        $_ -is [Management.Automation.Language.PipelineAst] -and
            $_.PipelineElements[0] -is [Management.Automation.Language.CommandAst] -and
            $_.PipelineElements[0].GetCommandName() -eq 'Refresh-Dashboard'
    }).Count -eq 0) 'The first refresh runs before the window is shown'
    Assert-Startup (@($top | Where-Object { $_.Extent.Text -match 'LiveTimer\.Start\(' }).Count -eq 0) 'The live refresh starts before the first load'
    $rendered = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.InvokeMemberExpressionAst] -and
            $node.Member.Value -eq 'Add_ContentRendered' -and $node.Extent.Text.Contains('Invoke-PanelInitialLoad')
    }, $true))
    Assert-Startup ($rendered.Count -eq 1) 'Expected one ContentRendered handler that starts the first load'
    $renderedText = $rendered[0].Extent.Text
    foreach ($needle in 'Show-PanelWindowInFront', "Write-PanelStartupTiming 'window shown'",
            'Dispatcher.BeginInvoke([System.Windows.Threading.DispatcherPriority]::Background') {
        Assert-Startup ($renderedText.Contains($needle)) "The first ContentRendered lost: $needle"
    }
    # Queued first, before the layout and the raise, so a failure in either cannot leave
    # the dashboard unloaded; inside it the first load comes before the update check
    # and the App info request.
    $first = $renderedText.IndexOf('$script:PanelStartup.Shown = $true')
    $queued = $renderedText.IndexOf('Dispatcher.BeginInvoke(')
    Assert-Startup ($first -gt 0 -and $queued -gt $first -and
        $queued -lt $renderedText.IndexOf('Update-PanelWindowLayout', $first) -and
        $queued -lt $renderedText.IndexOf('Show-PanelWindowInFront', $first)) 'The first load is not queued before the layout and the raise'
    $load = $renderedText.IndexOf('Invoke-PanelInitialLoad', $queued)
    $check = $renderedText.IndexOf('Start-PanelUpdateCheck', $queued)
    $request = $renderedText.IndexOf('Invoke-PanelRequest', $queued)
    Assert-Startup ($load -gt $queued -and $check -gt $load -and $request -gt $check) 'The first load does not come before the update check and the App info request'
    Assert-Startup (@($top | Where-Object { $_.Extent.Text -ceq 'Write-PanelHelperTiming' }).Count -eq 1) 'The helper timing is not logged'
    $helperLoad = @($top | Where-Object {
        $_ -is [Management.Automation.Language.TryStatementAst] -and $_.Body.Extent.Text.Contains('gesher-panel-native.ps1')
    })
    Assert-Startup ($helperLoad.Count -eq 1 -and $helperLoad[0].CatchClauses.Count -eq 1 -and
        $helperLoad[0].CatchClauses[0].Body.Extent.Text.Contains('$script:PanelStartup.HelperError = $_.Exception.GetType().Name')) 'A failed native helper is not recorded by its exception type'

    # Run the production handler: the dispatcher records what is queued, the layout and
    # the raise may throw. Only the WPF priority type is replaced by its name.
    $priority = '[System.Windows.Threading.DispatcherPriority]::Background'
    $handlerText = $rendered[0].Arguments[0].ScriptBlock.Extent.Text
    Assert-Startup ($handlerText.Contains($priority)) 'The first load is not queued at Background priority'
    $renderedHandler = [scriptblock]::Create($handlerText.Substring(1, $handlerText.Length - 2).Replace($priority, "'Background'"))
    & {
        $script:Calls = [Collections.Generic.List[string]]::new()
        function Update-PanelWindowLayout { $script:Calls.Add('layout'); if ($script:FailLayout) { throw [InvalidOperationException]::new('fixture layout failure') } }
        function Show-PanelWindowInFront { $script:Calls.Add('front'); if ($script:FailFront) { throw [ComponentModel.Win32Exception]::new(5) } }
        function Invoke-PanelInitialLoad { $script:Calls.Add('load') }
        function Start-PanelUpdateCheck([switch] $Automatic) { $script:Calls.Add("update:$Automatic") }
        function Invoke-PanelRequest { $script:Calls.Add('request') }
        function Write-PanelStartupTiming([string] $milestone, $milliseconds = $null, [string] $detail = '') { $script:Calls.Add("timing:$milestone|$detail") }
        $dispatcher = [PSCustomObject]@{ Queued = [Collections.Generic.List[object]]::new() }
        $dispatcher | Add-Member -MemberType ScriptMethod -Name BeginInvoke -Value { param($at, $action) $this.Queued.Add(@($at, $action)) }
        $window = [PSCustomObject]@{ Dispatcher = $dispatcher }
        foreach ($scenario in 'front-fails', 'layout-and-front-fail', 'shown') {
            $script:Calls.Clear(); $dispatcher.Queued.Clear()
            $script:FailFront = ($scenario -ne 'shown'); $script:FailLayout = ($scenario -eq 'layout-and-front-fail')
            $script:ActionState = @{ Closed = $false }
            $script:PanelStartup = @{ Shown = $false }
            $thrown = $null
            try { & $renderedHandler } catch { $thrown = $_.Exception }
            Assert-Startup ($dispatcher.Queued.Count -eq 1 -and [string]$dispatcher.Queued[0][0] -eq 'Background' -and $script:PanelStartup.Shown) "$scenario did not queue the first load"
            Assert-Startup (($script:Calls -join ',') -ceq $(if ($scenario -eq 'shown') { 'timing:window shown|,layout,front' } else { 'timing:window shown|,layout,front,timing:window to the front failed|Win32Exception' })) "$scenario first show: $($script:Calls -join ',')"
            Assert-Startup ($(if ($scenario -eq 'layout-and-front-fail') { $thrown -is [InvalidOperationException] } else { $null -eq $thrown })) "${scenario}: unexpected handler result $thrown"
            $script:Calls.Clear()
            $dispatcher.Queued[0][1].Invoke()
            Assert-Startup (($script:Calls -join ',') -ceq 'load,update:True,request') "$scenario first load order: $($script:Calls -join ',')"
            if ($scenario -eq 'shown') {
                # A later ContentRendered queues nothing and raises nothing.
                $script:Calls.Clear(); $dispatcher.Queued.Clear()
                & $renderedHandler
                Assert-Startup ($dispatcher.Queued.Count -eq 0 -and ($script:Calls -join ',') -ceq 'layout,update:True,request') "A later render: $($script:Calls -join ',')"
            }
        }
        # A panel closed before its first load ran checks for no update and takes no request.
        $script:Calls.Clear(); $dispatcher.Queued.Clear()
        $script:FailFront = $false; $script:FailLayout = $false
        $script:PanelStartup = @{ Shown = $false }
        & $renderedHandler
        $script:ActionState = @{ Closed = $true }
        $script:Calls.Clear()
        $dispatcher.Queued[0][1].Invoke()
        Assert-Startup (($script:Calls -join ',') -ceq 'load') "A closed panel went on after its first load: $($script:Calls -join ',')"
    }

    $script:PanelLogFile = Join-Path $fixture 'logs/control-panel.log'
    $script:PanelStartup = @{ Clock = [Diagnostics.Stopwatch]::StartNew(); ProcessMs = 5; HelperMs = 7; Shown = $false }
    $script:LiveTimer = [PSCustomObject]@{ Starts = 0 }
    $script:LiveTimer | Add-Member -MemberType ScriptMethod -Name Start -Value { $this.Starts++ }
    foreach ($scenario in 'shown', 'shown-minimized', 'first-read-fails') {
        [IO.File]::WriteAllText($script:PackagesPath, 'first!')
        $script:Reads = 0; $script:Shown = $null; $script:IsBusy = $false
        $script:MutateDuringRender = $false; $script:ExtraPaths = @(); $script:FailRead = $false
        $script:LiveTimer.Starts = 0
        $script:ActionState = @{ Closed = $false }
        $window = @{ IsVisible = $false; WindowState = 'Normal' }
        $script:ViewState = @{ AppFiles = @() }
        $script:LiveState = @{ Stamp = $null; AppsStamp = $null; PendingSince = $null; PendingFirst = $null;
            Tick = 0; WasVisible = $false; RecoveryAt = $null; InitialLoadPending = $true }
        $context = [PanelStartupContext]::new()
        $script:MetadataMonitor = [Gesher.PanelChangeMonitor]::new($context)
        $script:MetadataMonitor.add_Changed($changed)
        # ShowDialog: the window is visible (or minimized) and activated before it renders.
        $window.IsVisible = $true
        if ($scenario -eq 'shown-minimized') { $window.WindowState = 'Minimized' }
        Invoke-PanelMetadataVisibilityChanged
        Invoke-PanelMetadataActivated
        $context.Drain()
        Assert-Startup ($script:Reads -eq 0 -and $script:LiveTimer.Starts -eq 0) "$scenario read before the window rendered"
        $script:FailRead = ($scenario -eq 'first-read-fails')
        Invoke-PanelInitialLoad
        $script:FailRead = $false
        Assert-Startup ($script:Reads -eq 1 -and $script:LiveTimer.Starts -eq 1 -and -not $script:LiveState.InitialLoadPending) "$scenario first load did not read once and start the live refresh"
        Invoke-PanelInitialLoad
        Assert-Startup ($script:Reads -eq 1 -and $script:LiveTimer.Starts -eq 1) "$scenario loaded twice"
        $context.Drain()
        if ($scenario -eq 'shown-minimized') {
            $window.WindowState = 'Normal'
            Invoke-PanelMetadataVisibilityChanged
            Invoke-PanelMetadataActivated
        }
        if ($scenario -eq 'first-read-fails') {
            Assert-Startup (-not $script:LiveState.WasVisible) 'A failed first read was taken as shown'
            Invoke-LiveRefreshTick
            Assert-Startup ($script:Reads -eq 2 -and $script:Shown -ceq 'first!') 'The live refresh did not retry a failed first read'
        } else {
            Assert-Startup ($script:Shown -ceq 'first!') "$scenario did not show the first read"
            $script:LiveState.RecoveryAt = [DateTime]::MinValue
            Invoke-LiveRefreshTick
            Assert-Startup ($script:Reads -eq 1 -and -not $script:LiveState.PendingSince) "$scenario read again on the first live tick"
        }
        $script:MetadataMonitor.Dispose()
        $script:MetadataMonitor = $null
        $context.Drain()
    }
    # A load after the window closed reads nothing and starts nothing.
    $script:LiveState = @{ InitialLoadPending = $true }
    $script:ActionState = @{ Closed = $true }
    $script:Reads = 0; $script:LiveTimer.Starts = 0
    Invoke-PanelInitialLoad
    Assert-Startup ($script:Reads -eq 0 -and $script:LiveTimer.Starts -eq 0) 'A closed panel loaded its dashboard'

    # In front on the first show only when not minimized: Topmost on and off, then Activate.
    $window = [PSCustomObject]@{ WindowState = 'Minimized'; Sets = [Collections.Generic.List[bool]]::new(); Activations = 0 }
    $window | Add-Member -MemberType ScriptProperty -Name Topmost -Value { $false } -SecondValue { param($value) $this.Sets.Add([bool]$value) }
    $window | Add-Member -MemberType ScriptMethod -Name Activate -Value { $this.Activations++; $true }
    Show-PanelWindowInFront
    Assert-Startup ($window.Activations -eq 0 -and $window.Sets.Count -eq 0) 'A minimized panel was brought to the front'
    $window.WindowState = 'Normal'
    Show-PanelWindowInFront
    Assert-Startup ($window.Activations -eq 1 -and ($window.Sets -join ',') -eq 'True,False') 'The panel was not brought to the front'

    # The timing lines hold names and numbers only: a failed helper by its exception type.
    $script:PanelStartup = @{ Clock = [Diagnostics.Stopwatch]::StartNew(); ProcessMs = 5; HelperMs = 7; HelperError = $null; Shown = $false }
    Write-PanelHelperTiming
    $script:PanelStartup.HelperError = 'TypeLoadException'
    Write-PanelHelperTiming
    $script:PanelStartup.ProcessMs = $null
    Write-PanelHelperTiming
    $log = @([IO.File]::ReadAllLines($script:PanelLogFile))
    Assert-Startup ($log.Count -eq 6) "Unexpected startup log lines: $($log -join ' | ')"
    foreach ($line in $log) {
        Assert-Startup ($line -cmatch '\A\d{4}-\d\d-\d\d \d\d:\d\d:\d\d startup: (first refresh done|first refresh failed|helper ready|helper failed) at \d+ ms( \((took \d+ ms|IOException|(TypeLoadException; )?process started 5 ms before the script|TypeLoadException)\))?\z') "Unexpected startup log line: $line"
    }
    Assert-Startup (@($log -clike '*first refresh failed*(IOException)').Count -eq 1) 'A failed first read was not logged'
    Assert-Startup ($log[-3].EndsWith('startup: helper ready at 7 ms (process started 5 ms before the script)')) 'The helper timing line changed'
    Assert-Startup ($log[-2].EndsWith('startup: helper failed at 7 ms (TypeLoadException; process started 5 ms before the script)')) 'A failed native helper was logged as ready'
    Assert-Startup ($log[-1].EndsWith('startup: helper failed at 7 ms (TypeLoadException)')) 'A failed native helper line without the process start changed'
    Write-Host "PASS: control panel startup snapshots ($script:Checks checks; quiet startup performs one read)"
} finally {
    if ($script:MetadataMonitor) { $script:MetadataMonitor.Dispose() }
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
}
