# Guard Android 14 dynamic-code security on the installed system bootclasspath.
# This checks Inno's actual file publication contract without altering host files.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$installer = [IO.File]::ReadAllText((Join-Path $root 'tools/package/gesher.iss'))
$launcher = [IO.File]::ReadAllText((Join-Path $root 'tools/package/gesher-app.ps1'))
$posix = [IO.File]::ReadAllText((Join-Path $root 'compat/posix/src/fsops.cc'))

$jarMatch = [regex]::Match($launcher, '(?m)^\$jars\s*=\s*(?<values>.+)$')
if (-not $jarMatch.Success) { throw 'Cannot identify the production boot class path' }
$names = @([regex]::Matches($jarMatch.Groups['values'].Value, "'([^']+)'") |
    ForEach-Object { $_.Groups[1].Value + '.jar' })
if ($names.Count -ne 5) { throw "Expected 5 production boot jars; found $($names.Count)" }
if (-not $posix.Contains('FILE_ATTRIBUTE_READONLY') -or
    -not $posix.Contains('mode & W_OK')) {
    throw 'Cannot establish that read-only files deny guest write access'
}
foreach ($name in $names) {
    $entries = @($installer -split "\r?\n" |
        Where-Object { $_ -match ('^Source: "\{#BuildDir\}\\' +
            [regex]::Escape($name) + '"; DestDir: "\{app\}"') })
    if ($entries.Count -ne 1) { throw "Installer must contain exactly one $name entry" }
    if ($entries[0] -notmatch ';\s*Attribs:\s*readonly\s*;' -or
        $entries[0] -notmatch '\bignoreversion\b' -or
        $entries[0] -notmatch '\boverwritereadonly\b' -or
        $entries[0] -notmatch '\buninsremovereadonly\b') {
        throw "$name is missing read-only install / upgrade / uninstall handling"
    }
}
# This is deliberately NOT a blanket read-only policy for user data, databases,
# writable runtime state, or binaries with no applicable DCL admission rule.
$writableConfig = @($installer -split "\r?\n" |
    Where-Object { $_ -match '^Source: "\{#BuildDir\}\\build\.prop";' })
if ($writableConfig.Count -ne 1 -or $writableConfig[0] -match 'Attribs:\s*readonly') {
    throw 'Non-code configuration unexpectedly changed to read-only'
}
Write-Host 'PASS bootclasspath JARs are read-only in installer, upgrade-safe and removable'
