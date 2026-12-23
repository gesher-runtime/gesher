# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Execute the production addon script. Substitute network and final APK launcher
# only; profile discovery, file promotion, failure propagation and environment
# restoration run against real files. No downloads or Android runtime required.
param([string] $PackageDirectory = (Join-Path $PSScriptRoot '../../../tools/package'))
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$PackageDirectory = [IO.Path]::GetFullPath($PackageDirectory)
$addon = Join-Path $PackageDirectory 'gesher-app-microg.ps1'
$script:checks = 0
function Assert-Addon([bool] $condition, [string] $message) {
    if (-not $condition) { throw $message }
    $script:checks++
}
$saved = @{}
foreach ($name in 'GESHER_PROFILE', 'GESHER_PORTABLE', 'GESHER_PANEL_UI_LANGUAGE', 'LOCALAPPDATA', 'TEMP', 'GESHER_ADDON_CHECK_RECORD', 'GESHER_ADDON_CHECK_EXIT') {
    $saved[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}
$work = Join-Path ([IO.Path]::GetTempPath()) ('gesher-addon-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    $portable = Join-Path $work 'USB'
    $runtime = Join-Path $portable 'App'
    $normal = Join-Path $work 'Installed'
    foreach ($directory in $runtime, $normal) {
        New-Item -ItemType Directory -Path $directory -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $PackageDirectory 'gesher-runtime-files.ps1') -Destination $directory
        [IO.File]::WriteAllText((Join-Path $directory 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)][string[]] $Arguments)
. (Join-Path $PSScriptRoot 'gesher-runtime-files.ps1')
$profile = Set-GesherProfileEnvironment $PSScriptRoot
@{ Profile = $profile; Portable = $env:GESHER_PORTABLE; Arguments = $Arguments } |
    ConvertTo-Json | Set-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Encoding UTF8
exit ([int]$env:GESHER_ADDON_CHECK_EXIT)
'@)
    }
    [IO.File]::WriteAllText((Join-Path $portable 'portable.marker'), '')
    $env:GESHER_ADDON_CHECK_RECORD = Join-Path $work 'launched.json'
    $env:GESHER_ADDON_CHECK_EXIT = '0'
    $env:GESHER_PANEL_UI_LANGUAGE = 'en'
    $env:LOCALAPPDATA = Join-Path $work 'HostProfile'
    $env:TEMP = Join-Path $work 'HostTemp'
    $env:GESHER_PROFILE = Join-Path $work 'CallerProfile'
    $callerProfile = $env:GESHER_PROFILE
    $env:GESHER_PORTABLE = '0'
    $targetProfile = Join-Path $work 'ExplicitProfile'
    $apk = Join-Path $work 'supplied.apk'
    [IO.File]::WriteAllText($apk, 'APK boundary fixture')

    $probe = @{ Downloads = 0; FailDownload = $true; DownloadUri = ''; DownloadUris = [Collections.Generic.List[string]]::new() }
    function Invoke-WebRequest {
        param([string] $Uri, [string] $OutFile, [switch] $UseBasicParsing)
        $probe.Downloads++
        $probe.DownloadUri = $Uri
        $probe.DownloadUris.Add($Uri)
        [IO.File]::WriteAllText($OutFile, 'APK boundary fixture')
        if ($probe.FailDownload) { throw [IO.IOException]::new('Interrupted fixture download') }
    }

    & $addon -StoreOnly -StoreApk $apk -ProfileRoot $targetProfile -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq $targetProfile) 'Store install ignored its explicit new profile'
    Assert-Addon ($record.Portable -ceq '1') 'Portable store install enabled host integration'
    Assert-Addon ($record.Arguments[0] -ceq 'install' -and $record.Arguments[1] -ceq $apk) 'Supplied APK did not reach the launcher'
    Assert-Addon ($probe.Downloads -eq 0) 'Supplied APK unexpectedly triggered network access'
    Assert-Addon ($env:GESHER_PROFILE -ceq $callerProfile -and $env:GESHER_PORTABLE -ceq '0') 'Store launch leaked its environment to the caller'

    $env:GESHER_ADDON_CHECK_EXIT = '7'
    $failed = $false
    try { & $addon -StoreOnly -StoreApk $apk -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Failed APK launcher was reported as successful'
    Assert-Addon ($env:GESHER_PROFILE -ceq $callerProfile -and $env:GESHER_PORTABLE -ceq '0') 'Failed store launch leaked its environment'
    $env:GESHER_ADDON_CHECK_EXIT = '0'

    # An upgrade may leave a complete APK from the previous release in the cache.
    $downloads = Join-Path $targetProfile 'downloads'
    New-Item -ItemType Directory -Path $downloads -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $downloads 'AuroraStore-4.8.4.apk'), 'previous release')
    $cache = Join-Path $downloads 'AuroraStore-4.8.5.apk'
    $failed = $false
    try { & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted download unexpectedly succeeded'
    Assert-Addon (-not (Test-Path -LiteralPath $cache)) 'Interrupted download was cached as a complete APK'
    Assert-Addon (-not (Test-Path -LiteralPath ($cache + '.partial'))) 'Interrupted download left a partial file'
    Assert-Addon (-not (Test-Path -LiteralPath $env:TEMP)) 'Portable addon download wrote host TEMP'

    $probe.FailDownload = $false
    & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($probe.Downloads -eq 2) 'Retry reused interrupted bytes instead of downloading'
    $storeUrl = 'https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk'
    Assert-Addon ($probe.DownloadUri -ceq $storeUrl) 'Aurora download regressed from the pinned version'
    $setup = [IO.File]::ReadAllText((Join-Path $PackageDirectory 'gesher.iss'))
    Assert-Addon ($setup.Contains("DownloadOptional('$storeUrl',")) 'Setup and the store helper disagree on the Aurora release'
    Assert-Addon ((Test-Path -LiteralPath $cache) -and -not (Test-Path -LiteralPath ($cache + '.partial'))) 'Complete download was not atomically promoted'
    Assert-Addon ($record.Arguments[1] -ceq $cache) 'Portable cached APK did not reach the launcher'
    & $addon -StoreOnly -ProfileRoot $targetProfile -RuntimeDir $runtime
    Assert-Addon ($probe.Downloads -eq 2) 'Complete cached APK was downloaded again'

    # microG's automatic downloads: an interrupted one (or a stopped Control Center
    # operation) must not leave an APK a later run would take as downloaded.
    $microgRelease = [regex]::Match($setup, '(?m)^#define MicrogRelease "(v[0-9.]+)"').Groups[1].Value
    Assert-Addon ($microgRelease -and [IO.File]::ReadAllText($addon).Contains("`$microgRelease = '$microgRelease'")) 'Setup and the microG helper disagree on the microG release'
    $microgRoot = Join-Path $downloads 'gesher-microg-downloads'
    $microgCache = Join-Path $microgRoot $microgRelease
    $gmsCache = Join-Path $microgCache 'com.google.android.gms.apk'
    # An earlier release's cached APKs (the unversioned layout, or another release's
    # folder) are removed and never staged as this release.
    New-Item -ItemType Directory -Path (Join-Path $microgRoot 'v0.0.0') -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $microgRoot 'com.google.android.gms.apk'), 'previous release')
    [IO.File]::WriteAllText((Join-Path $microgRoot 'v0.0.0/com.google.android.gms.apk'), 'previous release')
    $probe.FailDownload = $true
    $failed = $false
    try { & $addon -AutoDownload -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted microG download unexpectedly succeeded'
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $microgRoot 'com.google.android.gms.apk')) -and
        -not (Test-Path -LiteralPath (Join-Path $microgRoot 'v0.0.0'))) 'An earlier release''s cached microG APK was kept'
    Assert-Addon ($probe.DownloadUri -clike "https://github.com/microg/GmsCore/releases/download/$microgRelease/*") 'microG download regressed from the pinned release'
    Assert-Addon (-not (Test-Path -LiteralPath $gmsCache) -and -not (Test-Path -LiteralPath ($gmsCache + '.partial'))) 'Interrupted microG download left a file a retry would reuse'
    # A killed helper (a stopped Control Center operation) runs no cleanup: its
    # partial file must be replaced, never promoted or reused.
    [IO.File]::WriteAllText($gmsCache + '.partial', 'stale partial download')
    $probe.FailDownload = $false
    $before = $probe.Downloads
    $probe.DownloadUris.Clear()
    # No Android runtime in this fixture: staging stops after the downloads.
    $retryError = $null
    try { & $addon -AutoDownload -ProfileRoot $targetProfile -RuntimeDir $runtime } catch { $retryError = $_.Exception.Message }
    Assert-Addon ($retryError -and -not $retryError.Contains('Interrupted fixture download')) "microG retry did not reach runtime staging: $retryError"
    Assert-Addon ($probe.Downloads -eq $before + 3) 'microG retry did not download each addon once'
    # Setup (gesher.iss) fetches the same files the helper does.
    foreach ($uri in $probe.DownloadUris) {
        Assert-Addon ($setup.Contains("DownloadOptional('$uri',")) "Setup and the microG helper disagree on a download: $uri"
    }
    Assert-Addon ([IO.File]::ReadAllText($gmsCache) -ceq 'APK boundary fixture') 'microG retry promoted a stale partial download'
    foreach ($name in 'com.google.android.gms.apk', 'com.android.vending.apk', 'com.google.android.gsf.apk') {
        $file = Join-Path $microgCache $name
        Assert-Addon ((Test-Path -LiteralPath $file) -and -not (Test-Path -LiteralPath ($file + '.partial'))) "Complete microG download was not promoted: $name"
    }
    # An APK passed explicitly is used even where it sits among the downloads the
    # cleanup removes: an earlier release's folder (passed relative to the current
    # folder) or the unversioned layout (passed through a '..' segment).
    $passedOld = Join-Path $microgRoot 'v0.0.0/com.google.android.gms.apk'
    $passedUnversioned = Join-Path $microgRoot 'com.android.vending.apk'
    New-Item -ItemType Directory -Path (Join-Path $microgRoot 'v0.0.0') -Force | Out-Null
    [IO.File]::WriteAllText($passedOld, 'passed explicitly')
    [IO.File]::WriteAllText($passedUnversioned, 'passed explicitly')
    $probe.FailDownload = $true
    $failed = $false
    Push-Location -LiteralPath $microgRoot
    try {
        & $addon -AutoDownload -GmsCoreApk 'v0.0.0/com.google.android.gms.apk' `
            -CompanionApk (Join-Path $microgRoot 'v0.0.0/../com.android.vending.apk') -ProfileRoot $targetProfile -RuntimeDir $runtime
    } catch { $failed = $true } finally { Pop-Location }
    Assert-Addon $failed 'Interrupted microG download unexpectedly succeeded'
    foreach ($passed in $passedOld, $passedUnversioned) {
        Assert-Addon ((Test-Path -LiteralPath $passed -PathType Leaf) -and
            [IO.File]::ReadAllText($passed) -ceq 'passed explicitly') "microG cache cleanup deleted an APK passed explicitly: $passed"
    }
    Remove-Item -LiteralPath (Join-Path $microgRoot 'v0.0.0'), $passedUnversioned -Recurse -Force
    # The cleanup of earlier releases never reaches through a reparse point: not a
    # linked cache folder (a portable profile someone else prepared), not a linked
    # release folder or file in it, and not a link nested in an earlier release's folder.
    function New-AddonLink([string] $Path, [string] $Target) {
        try { New-Item -ItemType SymbolicLink -Path $Path -Target $Target -ErrorAction Stop | Out-Null }
        catch {
            # Windows without the symbolic-link privilege: a junction for a folder.
            if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw }
            if (-not (Test-Path -LiteralPath $Target -PathType Container)) { return $false }
            New-Item -ItemType Junction -Path $Path -Target $Target | Out-Null
        }
        return $true
    }
    function New-LinkTarget([string] $Path) {
        New-Item -ItemType Directory -Force -Path (Join-Path $Path 'v0.0.0') | Out-Null
        foreach ($name in 'com.google.android.gms.apk', 'com.android.vending.apk.partial', 'v0.0.0/com.google.android.gms.apk') {
            [IO.File]::WriteAllText((Join-Path $Path $name), 'not this cache''s download')
        }
    }
    function Assert-LinkTarget([string] $Path, [string] $What) {
        foreach ($name in 'com.google.android.gms.apk', 'com.android.vending.apk.partial', 'v0.0.0/com.google.android.gms.apk') {
            $file = Join-Path $Path $name
            Assert-Addon ((Test-Path -LiteralPath $file -PathType Leaf) -and
                [IO.File]::ReadAllText($file) -ceq 'not this cache''s download') "microG cache cleanup deleted through $What`: $name"
        }
    }
    $linkProfile = Join-Path $work 'LinkedCacheProfile'
    $linkedRoot = Join-Path $work 'LinkedCacheTarget'
    New-LinkTarget $linkedRoot
    New-Item -ItemType Directory -Force -Path (Join-Path $linkProfile 'downloads') | Out-Null
    $null = New-AddonLink (Join-Path $linkProfile 'downloads/gesher-microg-downloads') $linkedRoot
    $probe.FailDownload = $true
    $failed = $false
    try { & $addon -AutoDownload -ProfileRoot $linkProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted microG download unexpectedly succeeded'
    Assert-LinkTarget $linkedRoot 'a linked cache folder'
    $nestedProfile = Join-Path $work 'NestedLinkProfile'
    $nestedRoot = Join-Path $nestedProfile 'downloads/gesher-microg-downloads'
    $nestedOld = Join-Path $nestedRoot 'v0.0.1'
    $linkedRelease = Join-Path $work 'LinkedReleaseTarget'
    $linkedNested = Join-Path $work 'NestedLinkTarget'
    $linkedFile = Join-Path $work 'LinkedApk.apk'
    New-LinkTarget $linkedRelease
    New-LinkTarget $linkedNested
    [IO.File]::WriteAllText($linkedFile, 'not this cache''s download')
    New-Item -ItemType Directory -Force -Path $nestedOld | Out-Null
    [IO.File]::WriteAllText((Join-Path $nestedOld 'com.google.android.gms.apk'), 'previous release')
    $null = New-AddonLink (Join-Path $nestedRoot 'v0.0.2') $linkedRelease
    $null = New-AddonLink (Join-Path $nestedOld 'nested') $linkedNested
    $fileLinked = New-AddonLink (Join-Path $nestedOld 'com.android.vending.apk') $linkedFile
    $failed = $false
    try { & $addon -AutoDownload -ProfileRoot $nestedProfile -RuntimeDir $runtime } catch { $failed = $true }
    Assert-Addon $failed 'Interrupted microG download unexpectedly succeeded'
    Assert-LinkTarget $linkedRelease 'a linked release folder'
    Assert-LinkTarget $linkedNested 'a link nested in an earlier release'
    if ($fileLinked) {
        Assert-Addon ([IO.File]::ReadAllText($linkedFile) -ceq 'not this cache''s download') 'microG cache cleanup deleted through a linked APK'
    }
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $nestedOld 'com.google.android.gms.apk'))) 'An earlier release''s cached microG APK was kept beside a link'
    Assert-Addon (Test-Path -LiteralPath (Join-Path $nestedOld 'nested')) 'An earlier release''s folder was removed with a link still in it'
    foreach ($link in (Join-Path $nestedOld 'nested'), (Join-Path $nestedOld 'com.android.vending.apk'),
            (Join-Path $nestedRoot 'v0.0.2'), (Join-Path $linkProfile 'downloads/gesher-microg-downloads')) {
        # Only the links themselves, so that the fixture's own cleanup cannot follow them.
        $item = Get-Item -LiteralPath $link -Force -ErrorAction SilentlyContinue
        if ($item -and ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            if ($item.PSIsContainer) { [IO.Directory]::Delete($link, $false) } else { [IO.File]::Delete($link) }
        }
    }

    $env:GESHER_PROFILE = $null
    & $addon -StoreOnly -StoreApk $apk -RuntimeDir $runtime
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq (Join-Path $portable 'Data')) 'Implicit addon profile diverged from the portable launcher'
    Assert-Addon (-not $env:GESHER_PROFILE) 'Implicit addon profile leaked into the caller'
    $env:GESHER_PORTABLE = '1'
    & $addon -StoreOnly -StoreApk $apk -RuntimeDir $normal
    $record = Get-Content -LiteralPath $env:GESHER_ADDON_CHECK_RECORD -Raw | ConvertFrom-Json
    Assert-Addon ($record.Profile -ceq (Join-Path $env:LOCALAPPDATA 'Gesher') -and $record.Portable -ceq '0') 'Regular addon launch inherited portable state'
    Assert-Addon ($env:GESHER_PORTABLE -ceq '1') 'Regular addon launch changed caller environment'
    Assert-Addon (-not (Test-Path -LiteralPath $env:LOCALAPPDATA)) 'Fixture unexpectedly wrote host profile data'
    # -Remove of addons published read-only (base.apk, a staged base.apk.new and extracted
    # libraries), and an interrupted removal that a rerun finishes.
    $removeProfile = Join-Path $work 'RemoveProfile'
    $addonPackages = 'com.google.android.gms', 'com.android.vending', 'com.google.android.gsf'
    $published = @()
    foreach ($package in $addonPackages) {
        $slot = Join-Path $removeProfile "system/priv-app/$package"
        New-Item -ItemType Directory -Force (Join-Path $slot 'lib/x86_64') | Out-Null
        foreach ($name in 'base.apk', 'base.apk.new', 'lib/x86_64/libfixture.so') {
            $file = Join-Path $slot $name
            [IO.File]::WriteAllText($file, 'published addon code')
            (Get-Item -LiteralPath $file).IsReadOnly = $true
            $published += $file
        }
    }
    function Set-RemoveFixtureMarkers {
        [IO.File]::WriteAllText((Join-Path $removeProfile 'microg.enabled'), 'official-microg-v1')
        [IO.File]::WriteAllText((Join-Path $removeProfile 'microg.release'), 'v0.0.0')
    }
    Set-RemoveFixtureMarkers
    $lockedFile = Join-Path $removeProfile 'system/priv-app/com.android.vending/base.apk'
    $held = [IO.File]::Open($lockedFile, 'Open', 'Read', 'None')
    $failed = $false
    try { & $addon -Remove -ProfileRoot $removeProfile -RuntimeDir $runtime } catch { $failed = $true } finally { $held.Dispose() }
    Assert-Addon $failed 'An addon file that could not be deleted was reported as removed'
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.enabled'))) 'A failed removal left microG enabled'
    Assert-Addon (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.release')) 'A failed removal forgot that it is incomplete'
    Assert-Addon (Test-Path -LiteralPath $lockedFile) 'The locked addon file disappeared'
    & $addon -Remove -ProfileRoot $removeProfile -RuntimeDir $runtime
    Assert-Addon (-not @($published | Where-Object { Test-Path -LiteralPath $_ }).Count) 'Read-only published addon code survived -Remove'
    Assert-Addon (-not (Test-Path -LiteralPath (Join-Path $removeProfile 'microg.release'))) 'Completed removal kept its release record'
    Write-Host "Portable addon checks passed ($script:checks)."
} finally {
    foreach ($name in $saved.Keys) { [Environment]::SetEnvironmentVariable($name, $saved[$name], 'Process') }
    Remove-Item -LiteralPath $work -Recurse -Force
}
