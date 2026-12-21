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
        'Invoke-PanelInitialLoad', 'Show-PanelWindowInFront', 'Write-PanelStartupTiming', 'Write-PanelLog') {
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
    Assert-Startup (@($top | Where-Object { $_.Extent.Text -like "Write-PanelStartupTiming 'helper ready'*" }).Count -eq 1) 'The helper timing is not logged'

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

    # The timing lines hold names and numbers only.
    Write-PanelStartupTiming 'helper ready' 7 'process started 5 ms before the script'
    $log = @([IO.File]::ReadAllLines($script:PanelLogFile))
    Assert-Startup ($log.Count -eq 4) "Unexpected startup log lines: $($log -join ' | ')"
    foreach ($line in $log) {
        Assert-Startup ($line -cmatch '\A\d{4}-\d\d-\d\d \d\d:\d\d:\d\d startup: (first refresh done|first refresh failed|helper ready) at \d+ ms( \((took \d+ ms|IOException|process started 5 ms before the script)\))?\z') "Unexpected startup log line: $line"
    }
    Assert-Startup (@($log -clike '*first refresh failed*(IOException)').Count -eq 1) 'A failed first read was not logged'
    Assert-Startup ($log[-1].EndsWith('startup: helper ready at 7 ms (process started 5 ms before the script)')) 'The helper timing line changed'
    Write-Host "PASS: control panel startup snapshots ($script:Checks checks; quiet startup performs one read)"
} finally {
    if ($script:MetadataMonitor) { $script:MetadataMonitor.Dispose() }
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
}
