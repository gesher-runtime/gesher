# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's live refresh on the protected runtime while the authority service
# (GesherUsbAuthority) is stopped. Each recovery tick reads `gesher-app status` three
# times; the native launcher no longer starts the service for that query (which asked
# Windows for administrator approval every 5 seconds) and fails it with
# ERROR_SERVICE_NOT_ACTIVE (1062) and a line on stderr instead. The panel shows that as a
# stopped device, runs no other command for it (no desktop-state), and still shows the
# staged Google Play services choice. Other failures keep reading as unavailable, as
# before. Runs the production functions under the panel's ErrorActionPreference Stop; on
# Windows PowerShell 5.1 the device boundary is a compiled gesher-app.exe stand-in, so
# its stderr line becomes an ErrorRecord as in the real panel. Elsewhere (Linux pwsh,
# whose process exit codes have 8 bits) it is a function bound to the same path that
# writes the same ErrorRecord.
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
$script:Checks = 0
function Assert-Stopped([bool] $okay, [string] $reason) {
    if (-not $okay) { throw "FAIL: $reason" }
    $script:Checks++
}

$tokens = $null; $parseErrors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput((Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
foreach ($name in 'Invoke-PrivateDesktopCommand', 'Sync-PrivateDesktopState', 'Get-PrivateDeviceStatus',
        'Get-DeviceStatus', 'Get-MicrogStatus', 'Get-FileStamp', 'Get-StateStamp', 'Test-PanelMetadataVisible',
        'Request-PanelMetadataRefresh', 'Invoke-LiveRefreshTick') {
    $definitions = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $false))
    if ($definitions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($definitions[0].Extent.Text))
}
foreach ($variable in '$script:LiveRefreshDebounceMs', '$script:LiveRefreshMaximumDelayMs', '$script:LiveRefreshRecoveryMs') {
    $assignments = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq $variable
    }, $false))
    if ($assignments.Count -ne 1) { throw "Expected one production assignment: $variable" }
    . ([scriptblock]::Create($assignments[0].Extent.Text))
}

# Declared boundaries: rendering, the application list and the metadata watch.
function Write-PanelLog([string] $message) { $script:Logged += $message }
function Get-PublicAppStamp { '-' }
function Get-AppFilesStamp { '' }
function Update-PanelMetadataWatch { }
function Refresh-Dashboard { $script:Refreshes++ }
function Update-DeviceView([bool] $running) { $script:Shown += $running }

$fixture = Join-Path ([IO.Path]::GetTempPath()) ('gesher-service-stopped-' + [guid]::NewGuid().ToString('N'))
$here = Join-Path $fixture 'app'
$root = Join-Path $fixture 'profile'
[void][IO.Directory]::CreateDirectory($here)
[void][IO.Directory]::CreateDirectory((Join-Path $root 'data/system'))
$native = Join-Path $here 'gesher-app.exe'
$calls = Join-Path $here 'calls.log'
$mode = Join-Path $here 'mode.txt'
$script:PrivateDesktop = $true
$script:PublicShellRoot = Join-Path $root 'public-shell'
$script:DesktopCache = Join-Path $script:PublicShellRoot 'desktop'
$script:AppWindowsFile = Join-Path $script:DesktopCache 'app-windows.properties'
$script:ProxyFile = Join-Path $script:DesktopCache 'proxy.properties'
$script:CameraFile = Join-Path $script:DesktopCache 'camera.properties'
$script:PcStorageFile = Join-Path $script:DesktopCache 'pc-storage.properties'
$script:PanelRequestsDir = Join-Path $script:DesktopCache 'requests'
$script:MetadataMonitor = $null
$script:IsBusy = $false
$script:ViewState = @{ Device = $null }
$window = @{ IsVisible = $true; WindowState = 'Normal' }

# The stand-in answers as gesher-app.exe does in each state: ready (desktop-state gives
# the microG record), stopped, the service not running (1062), a declined
# administrator approval from an older launcher (ERROR_CANCELLED, 1223) and the
# protected runtime not installed on this PC (ERROR_SERVICE_DOES_NOT_EXIST, 1060).
$windowsPowerShell = $PSVersionTable.PSEdition -ne 'Core'
try {
    if ($windowsPowerShell) {
        $standIn = Join-Path $fixture ('service-stopped-app-' + [guid]::NewGuid().ToString('N') + '.exe')
        Add-Type -OutputAssembly $standIn -OutputType ConsoleApplication -TypeDefinition @"
using System; using System.IO;
public static class GesherServiceStoppedAppFixture {
    public static int Main(string[] args) {
        var directory = Path.GetDirectoryName(typeof(GesherServiceStoppedAppFixture).Assembly.Location);
        File.AppendAllText(Path.Combine(directory, "calls.log"), string.Join(" ", args) + Environment.NewLine);
        var mode = File.ReadAllText(Path.Combine(directory, "mode.txt")).Trim();
        int status = mode == "service-stopped" ? 1062 : mode == "declined" ? 1223 : mode == "missing" ? 1060 : 0;
        if (status != 0) {
            Console.Error.WriteLine("Gesher private device operation failed (status " + status + ").");
            return status;
        }
        if (args.Length == 1 && args[0] == "status") Console.WriteLine(mode);
        else if (args.Length == 1 && args[0] == "desktop-state") Console.WriteLine("microg\tMQ==");
        return 0;
    }
}
"@
        Copy-Item -LiteralPath $standIn -Destination $native
    } else {
        [IO.File]::WriteAllText($native, 'placeholder: the alias below answers for this path')
        $global:ServiceStoppedFixtureDirectory = $here
        function global:Invoke-ServiceStoppedStandIn {
            $directory = $global:ServiceStoppedFixtureDirectory
            [IO.File]::AppendAllText((Join-Path $directory 'calls.log'), ($args -join ' ') + [Environment]::NewLine)
            $state = [IO.File]::ReadAllText((Join-Path $directory 'mode.txt')).Trim()
            $status = if ($state -eq 'service-stopped') { 1062 } elseif ($state -eq 'declined') { 1223 } elseif ($state -eq 'missing') { 1060 } else { 0 }
            if ($status) {
                # As Windows PowerShell 5.1 delivers a redirected native stderr line.
                Write-Error "Gesher private device operation failed (status $status)."
                $global:LASTEXITCODE = $status
                return
            }
            if ($args.Count -eq 1 -and $args[0] -eq 'status') { $state }
            elseif ($args.Count -eq 1 -and $args[0] -eq 'desktop-state') { "microg`tMQ==" }
            $global:LASTEXITCODE = 0
        }
        Set-Alias -Name $native -Value Invoke-ServiceStoppedStandIn -Scope Global
    }
    function Use-Device([string] $state) {
        [IO.File]::WriteAllText($mode, $state)
        Remove-Item -LiteralPath $calls -Force -ErrorAction SilentlyContinue
        $script:Shown = @(); $script:Logged = @(); $script:Refreshes = 0
    }
    function Get-Calls { if (Test-Path -LiteralPath $calls) { @([IO.File]::ReadAllLines($calls)) } else { @() } }
    # One recovery tick of a shown, idle Control Center, as the 500 ms heartbeat runs it.
    function Invoke-RecoveryTick {
        $script:LiveState.RecoveryAt = [DateTime]::MinValue
        Invoke-LiveRefreshTick
    }
    $script:LiveState = @{ Tick = 0; WasVisible = $true; InitialShowPending = $false; RecoveryAt = $null;
        Stamp = $null; AppsStamp = ''; PendingSince = $null; PendingFirst = $null }

    # Google Play services staged for the next start; a legacy ready file names a live
    # process, which must not make the private runtime's stopped device read as running.
    $microgMarker = Join-Path $root 'microg.enabled'
    $gmsApk = Join-Path $root 'system/priv-app/com.google.android.gms/base.apk'
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $gmsApk))
    [IO.File]::WriteAllText($microgMarker, '')
    [IO.File]::WriteAllText($gmsApk, 'apk')
    [IO.File]::WriteAllText((Join-Path $root 'data/system/gesher-device.ready'), "$PID")

    # The authority service is not running.
    Use-Device 'service-stopped'
    Assert-Stopped ((Get-PrivateDeviceStatus) -ceq 'stopped') 'A stopped authority service reads as a stopped device'
    Assert-Stopped ($LASTEXITCODE -eq 1062) "The stand-in answered ERROR_SERVICE_NOT_ACTIVE ($LASTEXITCODE)"
    Use-Device 'service-stopped'
    foreach ($tick in 1..4) { Invoke-RecoveryTick }
    $seen = Get-Calls
    Assert-Stopped ($seen.Count -eq 12 -and @($seen | Where-Object { $_ -cne 'status' }).Count -eq 0) "Each recovery tick runs only its three status queries: $($seen -join '; ')"
    Assert-Stopped ($script:Shown.Count -eq 4 -and @($script:Shown | Where-Object { $_ }).Count -eq 0) 'Every tick shows the device as stopped'
    Assert-Stopped ($null -eq $script:PrivateMicrogLoaded -and (Get-MicrogStatus) -ceq 'staged') 'The staged Google Play services choice is still shown'
    Assert-Stopped ($script:Logged.Count -eq 0) "A stopped service is no desktop state failure: $($script:Logged -join '; ')"
    Assert-Stopped ((Get-DeviceStatus) -eq $false) 'The Start button is offered (Get-DeviceStatus is false)'
    Remove-Item -LiteralPath $microgMarker -Force
    Assert-Stopped ((Get-MicrogStatus) -ceq 'inactive') 'Without a staged choice Google Play services read as not enabled'
    [IO.File]::WriteAllText($microgMarker, '')

    # The service comes back with a running device: the next tick reads its desktop state.
    Use-Device 'ready'
    Invoke-RecoveryTick
    $seen = Get-Calls
    Assert-Stopped (@($seen | Where-Object { $_ -ceq 'desktop-state' }).Count -eq 1 -and $script:Shown[-1]) "A running device is read and shown again: $($seen -join '; ')"
    Assert-Stopped ($script:PrivateMicrogLoaded -eq $true -and (Get-MicrogStatus) -ceq 'active') 'The running device reports Google Play services as loaded'

    # A stopped device on a running service is unchanged.
    Use-Device 'stopped'
    Assert-Stopped ((Get-PrivateDeviceStatus) -ceq 'stopped') 'A stopped device reads as stopped'
    Sync-PrivateDesktopState
    Assert-Stopped (@(Get-Calls | Where-Object { $_ -ceq 'desktop-state' }).Count -eq 0 -and $null -eq $script:PrivateMicrogLoaded) 'A stopped device has no desktop state to read'

    # Any other failure (here a declined approval) stays unavailable, as before.
    Use-Device 'declined'
    Assert-Stopped ($null -eq (Get-PrivateDeviceStatus)) 'Another failure reads as an unavailable device'
    Sync-PrivateDesktopState
    Assert-Stopped (@(Get-Calls | Where-Object { $_ -ceq 'desktop-state' }).Count -eq 0 -and $script:PrivateMicrogLoaded -eq $false) 'An unavailable device has no desktop state to read'

    # The protected runtime is not installed on this PC (issue #947): the device is unavailable
    # (as for any other failure), $script:ProtectedRuntimeMissing says so (the home screen then offers to install it), and the
    # live refresh still runs only its status queries: nothing is installed or elevated on its own.
    Use-Device 'missing'
    Assert-Stopped ($null -eq (Get-PrivateDeviceStatus) -and $script:ProtectedRuntimeMissing -eq $true) 'A missing protected runtime does not read as unavailable and missing'
    Assert-Stopped ($LASTEXITCODE -eq 1060) "The stand-in answered ERROR_SERVICE_DOES_NOT_EXIST ($LASTEXITCODE)"
    $missingStamp = Get-StateStamp
    Use-Device 'missing'
    foreach ($tick in 1..2) { Invoke-RecoveryTick }
    $seen = Get-Calls
    Assert-Stopped ($seen.Count -eq 6 -and @($seen | Where-Object { $_ -cne 'status' }).Count -eq 0) "A missing runtime's recovery ticks run only their status queries: $($seen -join '; ')"
    Assert-Stopped ($script:Shown.Count -eq 2 -and $script:ProtectedRuntimeMissing -eq $true) 'A missing runtime was not read on every tick'
    Use-Device 'declined'
    Assert-Stopped ($null -eq (Get-PrivateDeviceStatus) -and $script:ProtectedRuntimeMissing -eq $false) 'Another failure reads as a missing runtime'
    Assert-Stopped ((Get-StateStamp) -cne $missingStamp) 'The recovery stamp does not tell a missing runtime from another failure'
    Use-Device 'missing'
    [void](Get-PrivateDeviceStatus)
    Use-Device 'stopped'
    Assert-Stopped ((Get-PrivateDeviceStatus) -ceq 'stopped' -and $script:ProtectedRuntimeMissing -eq $false) 'An installed runtime still reads as missing'
    Use-Device 'missing'
    [void](Get-PrivateDeviceStatus)
    Use-Device 'service-stopped'
    Assert-Stopped ((Get-PrivateDeviceStatus) -ceq 'stopped' -and $script:ProtectedRuntimeMissing -eq $false) 'A stopped service still reads as a missing runtime'

    # Every command the Control Center runs on its own while shown is a state query, which
    # the native launcher never lets start the authority service.
    $launcher = [IO.File]::ReadAllText([IO.Path]::GetFullPath(
        (Join-Path (Split-Path -Parent $PanelPath) '../../compat/shell/private_device_launcher.cc')))
    Assert-Stopped ($launcher -cmatch 'const bool state_query = request\.operation == PrivateDeviceOperation::kStatus \|\|\s+command == L"desktop-state";' -and
        $launcher -cmatch '!elevated_retry && !state_query && status == ERROR_SERVICE_NOT_ACTIVE' -and
        $launcher -cmatch '!elevated_retry && !state_query && status == ERROR_ELEVATION_REQUIRED') 'The launcher exempts status and desktop-state from starting the service and from elevation'
} finally {
    if (-not $windowsPowerShell) {
        Remove-Alias -Name $native -Scope Global -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath Function:\Invoke-ServiceStoppedStandIn -Force -ErrorAction SilentlyContinue
        Remove-Variable -Name ServiceStoppedFixtureDirectory -Scope Global -ErrorAction SilentlyContinue
    }
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "Control Center with the authority service stopped: $script:Checks checks passed"
