# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
. (Join-Path $package 'gesher-diagnostics.ps1')
$script:Started = [Collections.Generic.List[object]]::new()
$script:NativeExportExit = 0
$script:NativeExportWrites = $true
function Start-Process([string] $FilePath, [string[]] $ArgumentList, [string] $WindowStyle, [switch] $Wait, [switch] $PassThru) {
    if ($ArgumentList[0] -eq 'export-logs') {
        if ($script:NativeExportExit -ne 1223 -and $script:NativeExportWrites) {
            $target = $ArgumentList[1].Trim('"')
            [void][IO.Directory]::CreateDirectory($target)
            [IO.File]::WriteAllText((Join-Path $target 'SAFE_MARKER protected.log'), 'protected win32=87 password=SAFE_MARKER')
            [IO.File]::WriteAllText((Join-Path $target 'collection.tsv'), 'SAFE_MARKER private source path')
            [IO.File]::WriteAllText((Join-Path $target 'root-security.txt'), 'SAFE_MARKER private SID')
        }
        return [pscustomobject]@{ ExitCode = $script:NativeExportExit }
    }
    $script:Started.Add([pscustomobject]@{ FilePath = $FilePath; ArgumentList = $ArgumentList })
}
# The rebuilt collection.txt of a filtered archive holds only these lines:
# fixed sentences, a timestamp, True/False, integers and fixed words.
function Assert-FilteredCollectionReport([string] $ZipPath, [string[]] $Expected) {
    $archive = [IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        $entry = $archive.GetEntry('collection.txt')
        if (-not $entry) { throw 'Filtered collection report missing' }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { $lines = @($reader.ReadToEnd() -split "`r?`n" | Where-Object { $_ }) } finally { $reader.Dispose() }
    } finally { $archive.Dispose() }
    $allowed = @(
        '^Filtered diagnostics\. Review before sharing: free-form application text may contain personal information\.$',
        '^Cookies, tokens, passwords and other credentials of any service, long encoded data, local identities, paths, URLs, contacts and device/network identifiers are filtered\.$',
        '^Original filenames, raw logcat, unknown formats and original collection reports are omitted\.$',
        '^Full diagnostics remain available separately for private troubleshooting\.$',
        '^Collected UTC: \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{7}Z$',
        '^Collection complete: (True|False)$',
        '^Protected collection: not run$',
        '^Protected collection exit code: -?\d+$',
        '^Protected report: (present|missing)$',
        '^Text files included: \d+$', '^Files omitted by format/report policy: \d+$', '^Files omitted after filtering failure: \d+$',
        '^Files cut short at an unclear value: \d+$')
    foreach ($line in $lines) {
        if (-not @($allowed | Where-Object { $line -cmatch $_ }).Count) { throw "Filtered collection report has an unlisted line: $line" }
    }
    foreach ($line in $Expected) {
        if ($lines -cnotcontains $line) { throw "Filtered collection report lacks: $line" }
    }
}
$scratch = Join-Path ([IO.Path]::GetTempPath()) ('gesher panel logs ' + [Guid]::NewGuid().ToString('N'))
try {
    $runtime = Join-Path $scratch 'runtime'
    $profile = Join-Path $scratch 'profile with spaces'
    [void][IO.Directory]::CreateDirectory($runtime)
    $logs = Join-Path $profile 'logs'
    if ((Get-PanelLogsLocation $runtime $profile) -cne $logs) { throw 'Legacy profile resolution changed' }
    $failed = $false
    try { Open-PanelLogsFolder $runtime $profile $logs } catch { $failed = $true }
    if (-not $failed -or [IO.Directory]::Exists($logs) -or $script:Started.Count) {
        throw 'Missing active folder must fail, not create/open an obsolete folder'
    }
    [void][IO.Directory]::CreateDirectory($logs)
    [IO.File]::WriteAllText((Join-Path $logs 'system_server.log'), 'kept')
    if (-not (Open-PanelLogsFolder $runtime $profile $logs)) { throw 'Readable legacy logs must remain browsable' }
    $start = $script:Started[0]
    if ($start.FilePath -ne (Join-Path $env:WINDIR 'explorer.exe') -or
        $start.ArgumentList.Count -ne 1 -or $start.ArgumentList[0] -cne ('"' + $logs + '"')) {
        throw 'Explorer must receive the exact active folder as one quoted argument'
    }
    # Exercise the real location reader and Open preflight. Only the native
    # boundary is replaced; Windows runs actual cmd stderr/exit codes so the
    # 5.1 Stop/ErrorRecord behavior is covered in its existing CI host.
    function Get-GesherText([string] $Key, [object[]] $Arguments = @()) {
        return $Key + '|' + ($Arguments -join '|')
    }
    $native = Join-Path $runtime 'gesher-app.exe'
    [IO.File]::WriteAllBytes($native, [byte[]]@())
    function Invoke-FixtureLogsLocation {
        if ($script:LookupNoStatus) { return $script:LookupPath }
        if ($script:LookupCode -eq 0) {
            $global:LASTEXITCODE = 0
            return $script:LookupPath
        }
        if ($env:OS -eq 'Windows_NT') {
            & (Join-Path $env:WINDIR 'System32/cmd.exe') /d /c ("echo fixture native stderr 1>&2 & exit /b " + $script:LookupCode)
        } else {
            # Linux truncates exit statuses to 8 bits. Model the 5.1 stderr
            # ErrorRecord while retaining the Windows status for local checks.
            Write-Error 'fixture native stderr'
            $global:LASTEXITCODE = $script:LookupCode
        }
    }
    Set-Alias -Name $native -Value Invoke-FixtureLogsLocation
    try {
        # Positive control: this exact nested native boundary must expose the
        # PowerShell 5.1 stderr/Stop trap that the production reader handles.
        if ($env:OS -eq 'Windows_NT' -and $PSVersionTable.PSVersion.Major -eq 5) {
            $script:LookupCode = 1223
            $nativeStderrStopped = $false
            try { & $native logs-location 2>$null | Out-Null } catch { $nativeStderrStopped = $true }
            if (-not $nativeStderrStopped) { throw 'The Windows 5.1 native-stderr positive control did not exercise Stop' }
        }
        # A previous command's successful status cannot authenticate a path
        # from a boundary that did not publish its own status.
        $script:LookupPath = $logs
        $script:LookupNoStatus = $true
        $global:LASTEXITCODE = 0
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        $script:LookupNoStatus = $false
        if ($offer -cne 'cp_logs_unresolved_export_offer|' -or $script:Started.Count -ne 1) {
            throw 'A stale successful exit status must not make an unconfirmed location valid'
        }
        $script:LookupCode = 1060
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        if ($offer -cne 'cp_logs_unresolved_export_offer|' -or $script:Started.Count -ne 1 -or $ErrorActionPreference -ne 'Stop') {
            throw 'Failed location lookup must offer available diagnostics without opening or guessing a directory, and restore Stop'
        }
        $script:LookupCode = 1223
        $cancelled = $false
        try { Get-PanelLogsOpenMessage $runtime $profile } catch [OperationCanceledException] { $cancelled = $true }
        if (-not $cancelled -or $script:Started.Count -ne 1 -or $ErrorActionPreference -ne 'Stop') {
            throw 'Cancelled location lookup must not offer a second consent request, and must restore Stop'
        }
        $script:LookupCode = 0
        $script:LookupPath = $logs
        $offer = Get-PanelLogsOpenMessage $runtime $profile
        if ($offer -cne ('cp_logs_export_offer|' + $logs) -or $script:Started.Count -ne 1) {
            throw 'Known protected location must offer export with the actual location'
        }
    } finally {
        Remove-Item -LiteralPath ('Microsoft.PowerShell.Core\Alias::' + $native)
        Remove-Item -LiteralPath $native
    }
    if ($null -ne (Get-PanelLogsOpenMessage $runtime $profile) -or $script:Started.Count -ne 2) {
        throw 'Readable legacy logs must still open directly without an export question'
    }
    # Keep the existing export-only assertions below independent of that open.
    $script:Started.RemoveAt(1)
    # The protected directory is readable even without elevation in this fixture.
    # Native mode must still route to export, never Explorer's permission prompt.
    $protectedLogs = Join-Path $scratch 'protected logs'
    [void][IO.Directory]::CreateDirectory($protectedLogs)
    [IO.File]::WriteAllText((Join-Path $protectedLogs 'system_server.log'), 'protected fixture')
    if (@(Get-ChildItem -LiteralPath $protectedLogs).Count -ne 1) { throw 'Protected-mode fixture must actually be readable' }
    $native = Join-Path $runtime 'gesher-app.exe'
    [IO.File]::WriteAllBytes($native, [byte[]]@())
    if ((Open-PanelLogsFolder $runtime $profile $protectedLogs) -or
        (Open-PanelLogsFolder $runtime $profile $logs) -or $script:Started.Count -ne 1) {
        throw 'Native mode must offer export even when its logs can be listed'
    }
    Remove-Item -LiteralPath $native
    if ((Open-PanelLogsFolder $runtime $profile $protectedLogs) -or $script:Started.Count -ne 1) {
        throw 'A resolved protected location must not become browsable when the native executable disappears'
    }
    $zip = Join-Path $scratch 'diagnostics.zip'
    if (-not (Export-PanelDiagnostics $runtime $profile $zip 'Full')) { throw 'Legacy collection failed' }
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($item in $archive.Entries) {
            if ($item.FullName.Contains('\')) { throw 'ZIP entry names must use forward slashes' }
        }
        $entry = $archive.GetEntry('desktop/system_server.log')
        if (-not $entry) { throw 'Actual log missing from ZIP' }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { if ($reader.ReadToEnd() -cne 'kept') { throw 'Exported log bytes changed' } } finally { $reader.Dispose() }
        if (-not $archive.GetEntry('collection.txt')) { throw 'Collection metadata missing' }
    } finally { $archive.Dispose() }
    # No silent full-success result when a log is unavailable.
    $locked = [IO.File]::Open((Join-Path $logs 'locked.log'), 'CreateNew', 'Write', 'None')
    try {
        if (Export-PanelDiagnostics $runtime $profile (Join-Path $scratch 'partial.zip') 'Full') { throw 'Partial export reported full success' }
    } finally { $locked.Dispose() }
    if ([IO.File]::ReadAllText((Join-Path $logs 'system_server.log')) -cne 'kept') { throw 'Source log modified' }
    # Exercise default export through real collection, filtering and ZIP writing.
    $beforeUser = $env:USERNAME
    $env:USERNAME = 'User'
    try {
        $fixture = @'
2026-12-15 10:20:30.405 win32=87 status=0xc0000005 java.lang.ExceptionInInitializerError
Gesher protected startup: stage=data.desktop-owner-root.validate win32=5 private_directory_reason=ace_desktop_user
Caused by: java.nio.file.AccessDeniedException: C:\Users\SAFE_MARKER\secret document.txt
    at com.gesher.server.Installer.install(Installer.java:432)
user=SAFE_MARKER
User@SAFE_MARKER.example
X-Goog-Api-Key: SAFE_MARKER
Cookie: SAFE_MARKER
account64 TYPE U0FGRV9NQVJLRVI=
http://example.test/?q=SAFE_MARKER
mailto:person@example.test?subject=SAFE_MARKER
file C:%5cUsers%5cSAFE_MARKER%5cprivate
file \Device\HarddiskVolume3\Users\SAFE_MARKER\secret.log
secret=first%0ASAFE_MARKER
password=first\u000ASAFE_MARKER
phone: +972-50-123-4567
IPv4 192.0.2.42 IPv6 fe80::42 MAC 12:34:56:78:9a:bc
O:S-1-12-1-123456789-123456789-123456789-123456789G:SY
12-20 18:31:29.591  1234  5678 D GmsGcmRegistration: handle Account x regId:fSAFEMARKER:APA91bSAFE_MARKER
12-20 18:31:29.592  1234  5678 D GcmService: GCM IN GMS regId: fSAFEMARKER:APA91bSAFE_MARKER
{"registration_id":"SAFE_MARKER","registrationId":"SAFE_MARKER"}
SID=g.SAFE_MARKER
LSID=g.SAFE_MARKER
'@
        # Encoded credentials: an OAuth token inside a protobuf-like request,
        # wrapped at 76 columns as Android Base64.DEFAULT logs it, plus
        # unwrapped url-safe and short encodings. Only the encoded form is in
        # the fixture, so every encoded fragment must be absent afterwards.
        $utf8 = [Text.Encoding]::UTF8
        $request = [byte[]](@(0x0a, 0x41) + $utf8.GetBytes('ya29.SAFE_MARKER_' + ('A1b2' * 12)) +
            @(0x12, 0x0b) + $utf8.GetBytes('Europe/Test') + @(0x1a, 0x05) + $utf8.GetBytes('Model') + (1..40))
        $wrapped = [Convert]::ToBase64String($request, [Base64FormattingOptions]::InsertLineBreaks) -split "`r`n"
        if ($wrapped.Count -lt 3 -or $wrapped[0].Length -ne 76 -or $wrapped[-1].Length -ge 64) { throw 'Wrapped fixture shape changed' }
        $encodedPrivate = [Collections.Generic.List[string]]::new()
        $encodedLines = [Collections.Generic.List[string]]::new()
        for ($i = 0; $i -lt $wrapped.Count; ++$i) {
            $encodedPrivate.Add($wrapped[$i])
            $encodedLines.Add('12-20 18:31:30.134  1234  5678 D GmsGcmRegistration: ' + $(if ($i -eq 0) { 'Registration request: ' } else { '' }) + $wrapped[$i])
        }
        $urlSafe = [Convert]::ToBase64String([byte[]](@(0xfb, 0xff) + $request)).TrimEnd('=').Replace('+', '-').Replace('/', '_')
        $short = [Convert]::ToBase64String([byte[]](@(0x0a, 0x10) + $utf8.GetBytes('ya29.SAFE_MARK') + @(0xfe, 0xff))).Replace('+', '-').Replace('/', '_')
        if ($short.Length -ge 64) { throw 'Short encoded fixture is too long' }
        $keyed = [Convert]::ToBase64String([byte[]](@(0x0a, 0x30) + $request))
        foreach ($value in @($urlSafe, $short, $keyed)) { $encodedPrivate.Add($value) }
        $encodedLines.Add('12-20 18:31:30.200  1234  5678 D Sync: blob ' + $urlSafe + ' done')
        $encodedLines.Add('12-20 18:31:30.202  1234  5678 D Sync: payload=' + $keyed)
        $encodedLines.Add('12-20 18:31:30.201  1234  5678 D Sync: short ' + $short + ' done')
        # Ordinary diagnostics keep short encodings, separators and digests.
        $pin = 'sha256/' + [Convert]::ToBase64String([Security.Cryptography.SHA256]::Create().ComputeHash($utf8.GetBytes('gesher')))
        $iconHash = [Convert]::ToBase64String($utf8.GetBytes('icon-hash-16byte'))
        $separator = '-' * 72
        $encodedLines.Add("12-20 18:31:31.000  1234  5678 E CertPin: pin $pin")
        $encodedLines.Add("12-20 18:31:31.001  1234  5678 D IconCache: hash $iconHash kept")
        $encodedLines.Add("12-20 18:31:31.002  1234  5678 I Separator: $separator")
        $fixture += "`n" + ($encodedLines -join "`n") + "`n"
        $personal = Join-Path $logs 'SAFE_MARKER document.log'
        [IO.File]::WriteAllText($personal, $fixture, [Text.UTF8Encoding]::new($false))
        [IO.File]::WriteAllBytes((Join-Path $logs 'SAFE_MARKER.logcat'), [Text.Encoding]::UTF8.GetBytes('GOLG SAFE_MARKER'))
        [IO.File]::WriteAllBytes((Join-Path $logs 'invalid.log'), [byte[]]@(255,254,0,65))
        [IO.File]::WriteAllText((Join-Path $logs 'oversized.log'), ('x' * 65537))
        [IO.File]::WriteAllText((Join-Path $logs 'embedded-nul.log'), "before`0SAFE_MARKER")
        $filteredZip = Join-Path $scratch 'filtered.zip'
        if (Export-PanelDiagnostics $runtime $profile $filteredZip) { throw 'Unsupported text must produce a partial result' }
        $archive = [IO.Compression.ZipFile]::OpenRead($filteredZip)
        $combined = ''
        try {
            foreach ($entry in $archive.Entries) {
                if ($entry.FullName -notmatch '^(collection|log-[0-9]{4})\.txt$') { throw 'Original or binary filename reached filtered ZIP' }
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $combined += $reader.ReadToEnd() } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
        Assert-FilteredCollectionReport $filteredZip @('Collection complete: True', 'Protected collection: not run', 'Files omitted after filtering failure: 3',
            'Files cut short at an unclear value: 0')
        foreach ($private in @(@('SAFE_MARKER','fSAFEMARKER','APA91b','U0FGRV9NQVJLRVI=','person@example.test','972-50-123-4567','192.0.2.42','fe80::42','12:34:56:78:9a:bc','S-1-12-1-', $profile, $runtime) + $encodedPrivate)) {
            if ($combined.Contains($private)) { throw "Private fixture survived filtering: $private" }
        }
        foreach ($technical in @('2026-12-15 10:20:30.405','win32=87','0xc0000005','java.lang.ExceptionInInitializerError','Caused by: java.nio.file.AccessDeniedException','Installer.java:432','Files omitted after filtering failure: 3','stage=data.desktop-owner-root.validate','private_directory_reason=ace_desktop_user',"CertPin: pin $pin","IconCache: hash $iconHash kept","Separator: $separator",'GmsGcmRegistration: Registration request: <filtered>','GmsGcmRegistration: handle Account x <filtered>')) {
            if (-not $combined.Contains($technical)) { throw "Useful diagnostics lost: $technical" }
        }
        if ([IO.File]::ReadAllText($personal) -cne $fixture) { throw 'Filtering changed source bytes' }
        # Every ambiguous physical multiline credential cuts its copy short:
        # nothing of the value, and nothing after it, is kept (issue #986).
        . (Join-Path $package 'gesher-diagnostics-filter.ps1')
        $cutMarker = '[rest of file removed by the diagnostics filter]'
        $cases = @(
            "Authorization: Bearer`n  SAFE_MARKER",
            "Authorization: Basic`n SAFE_MARKER",
            "Bearer`nSAFE_MARKER",
            "--password `"first`nSAFE_MARKER`"",
            "Cookie: a=123;`n  b=SAFE_MARKER",
            "{`"user`":`"test`",`"password`":`"first`nSAFE_MARKER`"}",
            "password:`nSAFE_MARKER",
            "account64`nSAFE_MARKER",
            ('{"password": "begin\"quote' + "`nSAFE_MARKER`"}"),
            ('{"password": "begin\"' + "`nSAFE_MARKER`"}"),
            ('{"password": "begin\", test' + "`nSAFE_MARKER`"}"),
            ("password='foo\'" + "`nSAFE_MARKER'"),
            # Values after a bare plural and open credential elements.
            "secrets:`n  db: SAFE_MARKER",
            "credentials:`n  github: SAFE_MARKER",
            "passwords =`n    SAFE_MARKER",
            "tokens:`n- SAFE_MARKER",
            "<Password>`nSAFE_MARKER`n</Password>",
            "<setting name=`"Password`" serializeAs=`"String`">`n<value>SAFE_MARKER</value>",
            "<string name=`"auth_token`">first`nSAFE_MARKER</string>",
            "<add key=`"ApiKey`"`n     value=`"SAFE_MARKER`"/>",
            "<Token>first`n  SAFE_MARKER</Token>",
            "<Token>first`nSAFE_MARKER</Token>",
            "<settings><Password>`n<Value>SAFE_MARKER</Value>",
            "I Http: body <Token>first`n   SAFE_MARKER</Token>",
            "api_keys:`n- SAFE_MARKER",
            # A curl command continued on the next records, with a user:password
            # value that may continue too.
            ('curl https://example.test \' + "`n" + '  -u admin:SAFE_MARKER \' + "`n" + '  -X POST'),
            ('curl.exe https://example.test `' + "`n" + '  -u admin:SAFE_MARKER `' + "`n" + '  -X POST'),
            ('curl https://example.test ^' + "`n" + '-u admin:SAFE_MARKER ^' + "`n" + '-X POST')
        )
        $caseSource = Join-Path $scratch 'cases'
        [void][IO.Directory]::CreateDirectory($caseSource)
        $caseNumber = 0
        foreach ($case in $cases) {
            $caseNumber++
            [IO.File]::WriteAllText((Join-Path $caseSource ('case-{0}.log' -f $caseNumber)), $case)
        }
        $caseTarget = Join-Path $scratch 'case-filtered'
        if (Write-FilteredDiagnostics $caseSource $caseTarget $true) { throw 'Ambiguous physical continuations reported a complete export' }
        if (@(Get-ChildItem -LiteralPath $caseTarget -Filter 'log-*.txt').Count -ne $cases.Count) { throw 'A file cut short was omitted' }
        foreach ($cut in Get-ChildItem -LiteralPath $caseTarget -Filter 'log-*.txt') {
            $cutText = [IO.File]::ReadAllText($cut.FullName)
            if ($cutText.Contains('SAFE_MARKER') -or -not $cutText.EndsWith($cutMarker + [Environment]::NewLine)) { throw "Ambiguous file contents leaked: $cutText" }
        }
        $caseReport = [IO.File]::ReadAllLines((Join-Path $caseTarget 'collection.txt'))
        if ($caseReport -cnotcontains "Files cut short at an unclear value: $($cases.Count)" -or $caseReport -cnotcontains 'Files omitted after filtering failure: 0' -or
            $caseReport -cnotcontains "Text files included: $($cases.Count)") { throw 'Files cut short were miscounted' }
        # A file is cut at the first record that may hold part of an unclear
        # value. The records before it are kept, filtered as usual, and one
        # marker line replaces the rest, also when a value seems to close.
        # The value may start before the record that makes it unclear: an
        # element left open in other text whose end tag comes later, a
        # value whose opening quote or key is on an earlier record, and an
        # element that the previous XML record left open.
        $head = @('I App: started', 'I Net: password=SAFE_MARKER ok', 'I Net: mail SAFE_MARKER@example.test')
        $headFiltered = @('I App: started', 'I Net: <filtered>', 'I Net: mail <filtered>')
        $cutCases = [ordered]@{
            'quote-earlier' = @(@('D Auth: password: "SAFE_MARKER', 'SAFE_MARKER"', 'I App: after the value'), @())
            'key-then-value' = @(@('password:', 'SAFE_MARKER', 'I App: after the value'), @())
            'bearer-then-token' = @(@('Authorization: Bearer', 'SAFE_MARKER', 'I App: after'), @())
            'folded' = @(@('password: SAFE_MARKER', '  SAFE_MARKER', 'I App: after'), @('<filtered>'))
            'list-item' = @(@('api_keys:', '- SAFE_MARKER', 'I App: after'), @('api_keys:'))
            'element-then-text' = @(@('<settings><Password>', 'SAFE_MARKER', '</Password></settings>', 'I App: after'), @())
            'element-and-text' = @(@('<Token>SAFE_MARKER', 'SAFE_MARKER</Token>', 'I App: after'), @())
            'closing-tag-later' = @(@('E Config: unexpected element <Token>', 'SAFE_MARKER', 'SAFE_MARKER</Token>', 'I App: after'), @())
            'closing-tag-encoded' = @(@('E Config: unexpected element <Token>', 'SAFE_MARKER', 'x%3C%2FToken%3E', 'I App: after'), @())
            'closing-tag-after-cut' = @(@('usage: --token <Token>', 'SAFE_MARKER', 'password:', 'SAFE_MARKER</Token>'), @())
            'closing-tag-encoded-after-cut' = @(@('usage: --token <Token>', 'SAFE_MARKER', 'password:', 'x%3C%2FToken%3E'), @())
            'closing-tag-on-cut-line' = @(@('usage: --token <Token>', 'SAFE_MARKER', 'password: v', '  SAFE_MARKER</Token>'), @())
            'first-open-element' = @(@('usage: --token <Token>', 'SAFE_MARKER', 'usage: --password <Password>', 'SAFE_MARKER', '</Password>'), @())
            'closing-tag-far' = @((@('usage: --token <Token>', 'SAFE_MARKER', 'password: "x" (primary)') + @('I App: filler') * 20 + @('x</Password>')), @())
            'open-element-unclosed' = @(@('usage: --token <token>', 'I App: kept', 'password:', 'SAFE_MARKER', '<Token>x</Token>'), @('usage: <filtered>', 'I App: kept'))
            'okhttp' = @(@('D/OkHttp: {', 'D/OkHttp:   "password":', 'D/OkHttp:     "SAFE_MARKER', 'D/OkHttp: SAFE_MARKER"', 'D/OkHttp: }'), @('D/OkHttp: {'))
            'okhttp-threadtime' = @(@('12-30 10:00:00.123  1234  5678 D OkHttp  : {', '12-30 10:00:00.124  1234  5678 D OkHttp  :   "password":',
                '12-30 10:00:00.125  1234  5678 D OkHttp  :     "SAFE_MARKER', '12-30 10:00:00.126  1234  5678 D OkHttp  : SAFE_MARKER"'),
                @('12-30 10:00:00.123  <filtered> D OkHttp  : {'))
            'okhttp-element' = @(@('D/OkHttp: <creds>', 'D/OkHttp: <Password>', 'D/OkHttp: SAFE_MARKER', 'D/OkHttp: </Password>'), @('D/OkHttp: <creds>'))
            'private-key' = @(@('key: -----BEGIN PRIVATE KEY-----', 'SAFE_MARKER', '-----END PRIVATE KEY-----', 'password: "SAFE_MARKER', 'SAFE_MARKER"'),
                @('key: <filtered>', '<filtered>', '<filtered>'))
            'decoded-newline' = @(@('I App: note a%0Ab', 'password: "SAFE_MARKER', 'SAFE_MARKER"'), @('I App: note a', 'b'))
        }
        $cutSource = Join-Path $scratch 'cut'
        [void][IO.Directory]::CreateDirectory($cutSource)
        $cutNames = @($cutCases.Keys)
        for ($i = 0; $i -lt $cutNames.Count; ++$i) {
            [IO.File]::WriteAllText((Join-Path $cutSource ('{0:D2}-{1}.log' -f $i, $cutNames[$i])), ((@($head) + $cutCases[$cutNames[$i]][0]) -join "`n") + "`n")
        }
        # The same records, CRLF-terminated and without a final line end.
        [IO.File]::WriteAllText((Join-Path $cutSource 'zz-crlf.log'), ((@($head) + @('password:', 'SAFE_MARKER')) -join "`r`n"))
        $cutTarget = Join-Path $scratch 'cut-filtered'
        if (Write-FilteredDiagnostics $cutSource $cutTarget $true) { throw 'A file cut short reported a complete export' }
        for ($i = 0; $i -lt $cutNames.Count; ++$i) {
            $actual = [IO.File]::ReadAllLines((Join-Path $cutTarget ('log-{0:D4}.txt' -f ($i + 1)))) -join '|'
            $expected = (@($headFiltered) + @($cutCases[$cutNames[$i]][1]) + @($cutMarker)) -join '|'
            if ($actual -cne $expected) { throw "File cut changed ($($cutNames[$i])): $actual" }
        }
        $crlf = [IO.File]::ReadAllText((Join-Path $cutTarget ('log-{0:D4}.txt' -f ($cutNames.Count + 1))))
        # A filtered field takes its record's CR with it, as before.
        $crlfExpected = @("I App: started`r", 'I Net: <filtered>', "I Net: mail <filtered>`r", $cutMarker)
        if ($crlf -cne (($crlfExpected -join [Environment]::NewLine) + [Environment]::NewLine)) { throw "CRLF file cut changed: $crlf" }
        $cutReport = [IO.File]::ReadAllLines((Join-Path $cutTarget 'collection.txt'))
        if ($cutReport -cnotcontains "Files cut short at an unclear value: $($cutNames.Count + 1)" -or $cutReport -cnotcontains 'Files omitted after filtering failure: 0') { throw 'Files cut short were miscounted' }
        # Text that cannot be read as log text omits the whole file, also
        # when it comes after an unclear value or before one.
        $wholeSource = Join-Path $scratch 'whole'
        [void][IO.Directory]::CreateDirectory($wholeSource)
        $utf8NoBom = [Text.UTF8Encoding]::new($false)
        [IO.File]::WriteAllBytes((Join-Path $wholeSource 'a-invalid-after.log'), [byte[]]($utf8NoBom.GetBytes("I App: started`npassword:`nSAFE_MARKER ") + @(255, 254, 10)))
        [IO.File]::WriteAllBytes((Join-Path $wholeSource 'b-invalid-before.log'), [byte[]]($utf8NoBom.GetBytes('I App: SAFE_MARKER ') + @(255, 10) + $utf8NoBom.GetBytes("password:`n")))
        [IO.File]::WriteAllText((Join-Path $wholeSource 'c-nul-after.log'), "I App: started`npassword:`nSAFE_MARKER`0`n")
        [IO.File]::WriteAllText((Join-Path $wholeSource 'd-long-after.log'), "I App: started`npassword:`n" + ('x' * 65537) + "`n")
        [IO.File]::WriteAllText((Join-Path $wholeSource 'e-control-before.log'), "I App: SAFE_MARKER`a`npassword:`n")
        $wholeTarget = Join-Path $scratch 'whole-filtered'
        if (Write-FilteredDiagnostics $wholeSource $wholeTarget $true) { throw 'Unreadable text reported a complete export' }
        if (@(Get-ChildItem -LiteralPath $wholeTarget -Filter 'log-*.txt').Count) { throw 'Unreadable text was cut short instead of omitted' }
        $wholeReport = [IO.File]::ReadAllLines((Join-Path $wholeTarget 'collection.txt'))
        if ($wholeReport -cnotcontains 'Files omitted after filtering failure: 5' -or $wholeReport -cnotcontains 'Files cut short at an unclear value: 0' -or
            $wholeReport -cnotcontains 'Text files included: 0') { throw 'Unreadable text was miscounted' }
        # Cookies, tokens and credentials of any service, by field, header,
        # query parameter or format. Each case pins what survives.
        $encodedGitHub = [Convert]::ToBase64String($utf8.GetBytes('id ghp_SAFE_MARKER1'))
        $encodedAws = [Convert]::ToBase64String($utf8.GetBytes('k=AKIASAFEMARKER0'))
        if ($encodedGitHub.Length -ge 64 -or $encodedAws.Length -ge 64) { throw 'Short encoded credential fixture is too long' }
        $credentialCases = [ordered]@{
            ('Enc: blob ' + $encodedGitHub + ' done') = 'Enc: blob <filtered> done'
            ('Enc: blob ' + $encodedAws + ' done') = 'Enc: blob <filtered> done'
            'Net: headers {Cookie: SID=SAFE_MARKER; HSID=SAFE_MARKER}' = 'Net: headers {<filtered>'
            'Net: Set-Cookie: __Secure-1PSID=SAFE_MARKER; Path=/; Secure' = 'Net: <filtered>'
            'Net: Authorization: Digest response="SAFE_MARKER"' = 'Net: <filtered>'
            'Net: Proxy-Authorization: Negotiate SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Goog-Spatula: SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Goog-Iap-Jwt-Assertion: SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Auth-Token: SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Service-Key: SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Custom-Secret: SAFE_MARKER' = 'Net: <filtered>'
            'Net: authTokens: [SAFE_MARKER]' = 'Net: <filtered>'
            'Web: cookie a=SAFE_MARKER; b=SAFE_MARKER' = 'Web: <filtered>'
            'Web: values HSID=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values APISID=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values SAPISID=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values SIDCC=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values NID=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values __Host-GAPS=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values SESSION=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values PHPSESSID=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values ASP.NET_SessionId=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values connect.sid=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values sid=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values pwd=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values db_pwd=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values passphrase: SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values private_key=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values AccountKey=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values SharedAccessSignature=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values aws_access_key_id = SAFE_MARKER' = 'Web: values <filtered>'
            'Web: redirect callback?code=SAFE_MARKER&state=x' = 'Web: redirect callback?<filtered>'
            'Web: redirect callback#id_token=SAFE_MARKER' = 'Web: redirect callback#<filtered>'
            'Web: sas sv=2020&sig=SAFE_MARKER&se=1' = 'Web: sas sv=2020&<filtered>'
            'Web: signed ?X-Amz-Signature=SAFE_MARKER' = 'Web: signed ?<filtered>'
            'Web: maps ?key=SAFE_MARKER' = 'Web: maps ?<filtered>'
            'Web: proxy //SAFE_MARKER:SAFE_MARKER@proxy.test:8080 ok' = 'Web: proxy <filtered> ok'
            'Fmt: unsigned eyJhbGciOiJub25lIn0.eyJTQUZFX01BUktFUiI6MX0. done' = 'Fmt: unsigned <filtered> done'
            'Fmt: google 4/0ASAFE_MARKER_0123456789abcdef done' = 'Fmt: google <filtered> done'
            'Fmt: google AIzaSAFE_MARKER_0123456789abcdefghijklm done' = 'Fmt: google <filtered> done'
            'Fmt: google GOCSPX-SAFE_MARKER done' = 'Fmt: google <filtered> done'
            'Fmt: google oauth2rt_1/SAFE_MARKER done' = 'Fmt: google <filtered> done'
            'Fmt: github ghp_SAFEMARKER0123456789abcdefghij done' = 'Fmt: github <filtered> done'
            'Fmt: github github_pat_11SAFE_MARKER_0123456789 done' = 'Fmt: github <filtered> done'
            'Fmt: gitlab glpat-SAFE_MARKER_0123456789 done' = 'Fmt: gitlab <filtered> done'
            'Fmt: slack xoxb-0123456789-SAFE_MARKER done' = 'Fmt: slack <filtered> done'
            'Fmt: aws AKIASAFEMARKER012345 done' = 'Fmt: aws <filtered> done'
            'Fmt: stripe sk_live_SAFEMARKER0123 done' = 'Fmt: stripe <filtered> done'
            'Fmt: sk-style sk-proj-SAFE_MARKER_0123456789 done' = 'Fmt: sk-style <filtered> done'
            'Fmt: fcm id=fSAFE_MARKER:APA91bSAFE_MARKER done' = 'Fmt: fcm id=<filtered> done'
            'Fmt: msa EwBwSAFEMARKER0123456789abcdefghijklmnopqrstuvwxyz done' = 'Fmt: msa <filtered> done'
            'Fmt: msa M.R3_BAY.-SAFE_MARKER0123456789abc done' = 'Fmt: msa <filtered> done'
            # PowerShell, curl and other command-line credentials.
            'Ps: -Credential $cred -Password SAFE_MARKER' = 'Ps: <filtered>'
            'Ps: Get-Thing -Token SAFE_MARKER -Name x' = 'Ps: Get-Thing <filtered>'
            'Ps: Get-Thing -ApiKey SAFE_MARKER' = 'Ps: Get-Thing <filtered>'
            'Ps: ConvertTo-SecureString "SAFE_MARKER" -AsPlainText -Force' = 'Ps: <filtered>'
            "Ps: New-Object PSCredential('u', (ConvertTo-SecureString 'SAFE_MARKER' -AsPlainText -Force))" = "Ps: New-Object PSCredential('u', (<filtered>"
            'Cli: curl -u admin:SAFE_MARKER example.test' = 'Cli: curl <filtered>'
            'Cli: curl -uadmin:SAFE_MARKER example.test' = 'Cli: curl <filtered>'
            'Cli: curl -U proxy:SAFE_MARKER example.test' = 'Cli: curl <filtered>'
            'Cli: curl -u "my user:SAFE MARKER" example.test' = 'Cli: curl <filtered>'
            'Cli: curl.exe -s -ubob:SAFE_MARKER example.test' = 'Cli: curl.exe -s <filtered>'
            'Cli: curl --proxy-user proxy:SAFE_MARKER example.test' = 'Cli: curl <filtered>'
            'Cli: openssl enc -pass pass:SAFE_MARKER' = 'Cli: openssl enc <filtered>'
            'Cli: app --pass SAFE_MARKER' = 'Cli: app <filtered>'
            'Cli: app --key SAFE_MARKER' = 'Cli: app <filtered>'
            'Web: values api_keys=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values ClientKeys: SAFE_MARKER' = 'Web: values <filtered>'
            # XML credential elements and entries.
            'Xml: <Password>SAFE_MARKER</Password>' = 'Xml: <filtered><<filtered>'
            'Xml: <entry key="password">SAFE_MARKER</entry>' = 'Xml: <filtered><<filtered>'
            'Xml: <string name="auth_token">SAFE_MARKER</string>' = 'Xml: <string <filtered>'
            'Xml: <add key="ApiKey" value="SAFE_MARKER" />' = 'Xml: <filtered>'
            'Xml: <pass>SAFE_MARKER</pass>' = 'Xml: <filtered><<filtered>'
            'Json: {"pin":"SAFE_MARKER","pass":"SAFE_MARKER"}' = 'Json: {"<filtered>'
            # Further headers and session cookies.
            'Net: Cookie2: SAFE_MARKER' = 'Net: <filtered>'
            'Net: Set-Cookie2: a=SAFE_MARKER' = 'Net: <filtered>'
            'Net: WWW-Authenticate: Negotiate SAFE_MARKER' = 'Net: <filtered>'
            'Net: X-Firebase-AppCheck: SAFE_MARKER' = 'Net: <filtered>'
            'Web: values laravel_session=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values auth_session=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values ESTSAUTHPERSISTENT=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values cf_clearance=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values __cf_bm=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values ASPSESSIONIDQASDFGHJ=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values max_tokens=SAFE_MARKER' = 'Web: values <filtered>'
            'Web: values secrets: [SAFE_MARKER]' = 'Web: values <filtered>'
            'Web: values token=nullSAFE_MARKER' = 'Web: values <filtered>'
            'Web: cookie uid=SAFE_MARKER_0123456789' = 'Web: <filtered>'
            # Ordinary diagnostics that resemble those names stay intact.
            'W Resources: Drawable not found resId=0x7f080123 theme=AppTheme' = $null
            'SafetySource { mId=x, mTitleResId=12345, mSummaryResId=678 }' = $null
            'I Theme: applying themeResId=0x7f1301a2 to activity MainActivity' = $null
            'D BLE: ScanResult{device=x, advertisingSid=255, txPower=127}' = $null
            'Desktop SID: S-1-5-18 access=granted' = $null
            'I WinEvent: TargetUserSid: S-1-5-18 LogonType: 5' = $null
            'E Installer: exit_code=3 errorCode=0x80070005 resultCode=-1' = $null
            'D KeyEvent: keyCode=KEYCODE_A key=29 cacheKey=7 hotkey=none' = $null
            'I Package: signature=valid state=installed' = $null
            'D Settings: sync_adapter_registration_ids_count=3 next=4' = $null
            'I Browser: Cookies are disabled for this profile' = $null
            'D Http: cookie-less request completed in 23 ms' = $null
            'I Locale: sk-SK selected, task-switcher-configuration-enabled-for-everything' = $null
            'E Crash: java.lang.IllegalStateException: akiaSOMETHINGLOWERCASE1 Ewa not found' = $null
            'I Model: m.sid.value m.resid=7 nid count 3' = $null
            'Ps: Get-Process -Name gesher -Id 4' = $null
            'Cli: ps -u root' = $null
            'Cli: python -u script.py: error' = $null
            'Cli: docker run -u 1000:1000 gesher/img' = $null
            'Cli: gesher.exe -update:check -verbose' = $null
            '   at Gesher.Auth.TokenService.<RefreshToken>d__5.MoveNext() in Service.cs:line 42' = $null
            '   at Gesher.Panel.<GetSession>b__12_0()' = $null
            '   at <GetToken>d__5.MoveNext()' = $null
            'I Input: keys: 3 api_keys=2 hotkeys: none' = $null
            'java.lang.ClassCastException: Optional<AccessToken> cannot be cast' = $null
            'D Http: Map<String, Token> entries=2 List<Cookie> size=3' = $null
            'D Ndk: std::cout << (failures == 0 ? "PASS" : "FAIL")' = $null
            'D Cfg: <Pin>4 <bypass>1 <compass>2' = $null
            'I Llm: tokens=5 max_tokens=4096 prompt_tokens=100 completion_tokens=412' = $null
            'I AppContainer tokens: 3 capabilities: 12' = $null
            'I Flags: hasToken=FALSE password=null setCookie: true clientKey: (none) hasAccessKey=false' = $null
            'D Crypt: cookies: 4 secrets: 3 credentials: none password=""' = $null
            'I Store: Loaded tokens:' = $null
            'I CookieSync: cookies synced count=12' = $null
            'I Gesher: cookie support enabled, mode = strict' = $null
            'D Net: Cookie jar has 0 cookies; cookieStore=empty' = $null
            'D Net: cookie policy=strict' = $null
            'viewlife: cookie write callback=true stored=true ms=12' = $null
            'PASS WebView process fixture: x handled=true new-view-js hidden-cookie-service callbacks=0' = $null
            'D Config: cache-key=thumb_42 partition-key=p1 Idempotency-Key: 1234' = $null
            'D Config: Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==' = $null
            'D Cmd: app --copy-and-update-profile-key now' = $null
            'D Http: ?code=403 forbidden' = $null
            'D Sync: SESSION_STATE=ACTIVE SESSION_ID_GENERATOR=v2' = $null
            'D Config: SESSION: started NID: 42' = $null
            'D Tag: EYJABCDEFGHIJKLMNOP kept' = $null
            'D Net: Proxy-Authenticate scheme: NTLM' = $null
            'Gesher protected startup: stage=data.desktop-owner-root.validate win32=5 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none broker_exit=0x00000001 system_server_exit=0xc0000005 runtime_acl_phase=apply runtime_acl_path=outside-runtime private_directory_reason=ace_desktop_user' = $null
            # The folder below a profile root that startup refused (issue #868): a fixed token, kept whole.
            'Gesher protected startup: stage=data.protected-directories.validate win32=5 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none protected_directory=logs private_directory_reason=ace_desktop_user' = $null
            'Gesher protected startup: stage=data.protected-directories.validate win32=5 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none protected_directory=user_de-0 private_directory_reason=ace_desktop_user' = $null
            # The data conflict the Control Center's Choose data reads (ADR 0101), kept whole when filtered.
            'Gesher protected startup: stage=data.private-migration.target-conflict win32=183 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none' = $null
            # A protected data folder the broker may not read, and existing data kept without an old folder.
            'Gesher protected startup: stage=data.private-migration.target-existing-unreadable win32=5 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none' = $null
            'Gesher protected startup: stage=data.private-migration.legacy-absent win32=5 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none' = $null
        }
        foreach ($case in $credentialCases.GetEnumerator()) {
            $expected = $(if ($null -eq $case.Value) { $case.Key } else { $case.Value })
            $actual = [GesherDiagnosticsFilter]::Redact($case.Key, [string[]]@())
            if ($actual -cne $expected) { throw "Credential filtering changed: '$($case.Key)' became '$actual', expected '$expected'" }
        }
        # A private key block is removed up to its end marker, across records
        # and whatever their indentation; the file itself is kept.
        $keySource = Join-Path $scratch 'private-key'
        [void][IO.Directory]::CreateDirectory($keySource)
        $keyLog = @(
            'before the block',
            'key: -----BEGIN OPENSSH PRIVATE KEY-----',
            '  SAFE_MARKER indented',
            'SAFE_MARKER plain',
            '-----END OPENSSH PRIVATE KEY----- after the block',
            '{"private_key": "-----BEGIN PRIVATE KEY-----\nSAFE_MARKER\n-----END PRIVATE KEY-----\n", "type": "service_account"}',
            'between blocks',
            '-----BEGIN EC PRIVATE KEY-----',
            'SAFE_MARKER unterminated',
            'also SAFE_MARKER') -join "`n"
        [IO.File]::WriteAllText((Join-Path $keySource 'key.log'), $keyLog)
        $keyTarget = Join-Path $scratch 'private-key-filtered'
        if (-not (Write-FilteredDiagnostics $keySource $keyTarget $true)) { throw 'Private key block omitted the whole file' }
        $keyFiltered = [IO.File]::ReadAllLines((Join-Path $keyTarget 'log-0001.txt')) -join '|'
        $keyExpected = @('before the block', 'key: <filtered>', '<filtered>', '<filtered>', '<filtered> after the block',
            '{"<filtered>', 'between blocks', '<filtered>', '<filtered>', '<filtered>') -join '|'
        if ($keyFiltered -cne $keyExpected) { throw "Private key block filtering changed: $keyFiltered" }
        # Android preferences, indented JSON and a bare plural that ends its
        # line before an unindented record keep their file; only the
        # credential values are removed.
        $xmlSource = Join-Path $scratch 'xml'
        [void][IO.Directory]::CreateDirectory($xmlSource)
        $xmlLog = @(
            '<map>',
            '    <string name="auth_token">SAFE_MARKER</string>',
            '    <string name="refresh_token">SAFE_MARKER</string>',
            '    <boolean name="first_run" value="false" />',
            '</map>',
            '{',
            '  "password": "SAFE_MARKER",',
            '  "count": 3',
            '}',
            'I Store: Loaded tokens:',
            'I Store: count=3') -join "`n"
        [IO.File]::WriteAllText((Join-Path $xmlSource 'prefs.log'), $xmlLog)
        $xmlTarget = Join-Path $scratch 'xml-filtered'
        if (-not (Write-FilteredDiagnostics $xmlSource $xmlTarget $true)) { throw 'Android preferences or indented JSON omitted the whole file' }
        $xmlFiltered = [IO.File]::ReadAllLines((Join-Path $xmlTarget 'log-0001.txt')) -join '|'
        $xmlExpected = @('<map>', '    <string <filtered>', '    <string <filtered>', '    <boolean <filtered>', '<<filtered>',
            '{', '  "<filtered>', '  "count": 3', '}', 'I Store: Loaded tokens:', 'I Store: count=3') -join '|'
        if ($xmlFiltered -cne $xmlExpected) { throw "Preferences filtering changed: $xmlFiltered" }
        # Long whitespace runs around a field separator are read once: the
        # file is neither slowed down nor omitted after a timeout.
        $spaces = ' ' * 60000
        $linearCases = [ordered]@{
            ('tokens' + $spaces + ':') = $null
            ('tokens' + $spaces + '=' + $spaces + '5') = $null
            ('I x: cookies' + $spaces + ': 4 password=' + $spaces + 'SAFE_MARKER') = ('I x: cookies' + $spaces + ': 4 <filtered>')
        }
        foreach ($case in $linearCases.GetEnumerator()) {
            $expected = $(if ($null -eq $case.Value) { $case.Key } else { $case.Value })
            if ([GesherDiagnosticsFilter]::Redact($case.Key, [string[]]@()) -cne $expected) { throw 'Long separator whitespace changed filtering' }
        }
        $linearSource = Join-Path $scratch 'linear'
        [void][IO.Directory]::CreateDirectory($linearSource)
        [IO.File]::WriteAllText((Join-Path $linearSource 'spaces.log'), ('tokens' + $spaces + ":`nnext"))
        $linearTarget = Join-Path $scratch 'linear-filtered'
        if (-not (Write-FilteredDiagnostics $linearSource $linearTarget $true)) { throw 'Long separator whitespace omitted the file' }
        if (([IO.File]::ReadAllLines((Join-Path $linearTarget 'log-0001.txt')) -join '|') -cne ('tokens' + $spaces + ':|next')) { throw 'Long separator whitespace changed the file' }
        # A value that may continue on an indented record still cuts the file
        # from its record on.
        $openSource = Join-Path $scratch 'open-element'
        [void][IO.Directory]::CreateDirectory($openSource)
        [IO.File]::WriteAllText((Join-Path $openSource 'open.log'), "<string name=`"auth_token`">`n    SAFE_MARKER`n</string>")
        if (Write-FilteredDiagnostics $openSource (Join-Path $scratch 'open-filtered') $true) { throw 'Open credential element accepted' }
        if ([IO.File]::ReadAllText((Join-Path $scratch 'open-filtered/log-0001.txt')) -cne ($cutMarker + [Environment]::NewLine)) { throw 'Open credential element kept' }
        # Continued curl commands, placeholders, personal fields before list
        # items and logcat tags keep their file; only the values go.
        $keptSource = Join-Path $scratch 'kept'
        [void][IO.Directory]::CreateDirectory($keptSource)
        $keptLog = @(
            'curl https://example.test \',
            '  -X POST \',
            '  -u admin:SAFE_MARKER',
            'curl.exe https://example.test `',
            '  -u admin:SAFE_MARKER',
            'curl https://example.test ^',
            '-u admin:SAFE_MARKER',
            'docker run -u 1000:1000 gesher/img',
            'I Pkg: package name: com.example.app',
            '- installed',
            'usage: gesher-cli login --token <token>',
            '  --token <token>',
            '      Use the given token',
            'D Net: example: Authorization: Bearer <token>',
            'E Config: unexpected element <Password>',
            '   at Gesher.Config.Load()',
            'System.Xml.XmlException: Unexpected element <AccessToken> in response',
            '   at System.Xml.XmlReader.Read()',
            '<Password>',
            '</Password>',
            'keys: 5',
            '- item',
            '12-21 10:00:00.000  1234  5678 E Auth    : [GoogleAuthUtil] GetToken failed with status code: NeedPermission',
            'W/Auth: [AccountManager] account not found',
            'I/GmsAuth( 1234): getToken() ok',
            'I/Foo: Auth: Bearer SAFE_MARKER',
            'W/Auth: Bearer SAFE_MARKER',
            '12-21 10:00:00.001  1234  5678 I Token   : SAFE_MARKER',
            'I/Password( 12): SAFE_MARKER') -join "`n"
        [IO.File]::WriteAllText((Join-Path $keptSource 'kept.log'), $keptLog)
        $keptTarget = Join-Path $scratch 'kept-filtered'
        if (-not (Write-FilteredDiagnostics $keptSource $keptTarget $true)) { throw 'Unambiguous records omitted the whole file' }
        $keptFiltered = [IO.File]::ReadAllLines((Join-Path $keptTarget 'log-0001.txt')) -join '|'
        $keptExpected = @('curl <filtered>', '  -X POST \', '  <filtered>', 'curl.exe <filtered>', '  <filtered>', 'curl <filtered>', '<filtered>',
            'docker run -u 1000:1000 gesher/img', 'I Pkg: package <filtered>', '- installed', 'usage: gesher-cli login <filtered>', '  <filtered>',
            '      Use the given token', 'D Net: example: <filtered>', 'E Config: unexpected element <filtered>', '   at Gesher.Config.Load()',
            'System.Xml.XmlException: Unexpected element <filtered>', '   at System.Xml.XmlReader.Read()', '<filtered>', '<<filtered>', 'keys: 5', '- item',
            '12-21 10:00:00.000  <filtered> E Auth    : [GoogleAuthUtil] GetToken failed with status code: NeedPermission',
            'W/Auth: [AccountManager] account not found', 'I/GmsAuth( 1234): getToken() ok', 'I/Foo: <filtered>', 'W/Auth: <filtered>',
            '12-21 10:00:00.001  <filtered> I <filtered>', 'I/<filtered>') -join '|'
        if ($keptFiltered -cne $keptExpected) { throw "Unambiguous record filtering changed: $keptFiltered" }
        # Startup timing (StartupTiming, and the protected authority's slow
        # restore record) holds fixed words, numbers and a package name, so
        # filtering keeps every line whole (issue #964). The log is CRLF, as
        # on Windows. The filter splits records at LF and keeps the CR in the
        # record before writing its own line end, so compare record text,
        # without line-end CRs.
        $timingSource = Join-Path $scratch 'timing'
        [void][IO.Directory]::CreateDirectory($timingSource)
        $timingLog = @(
            'system_server: startup timing: data-recovery elapsed_ms=12',
            'system_server: startup timing: install-restore com.ideomobile.hapoalim elapsed_ms=2400',
            'protected authority: install-restore com.ideomobile.hapoalim total_ms=2410 refresh_ms=812 grants_ms=1540 revoked_entries=5321 data_mode=private',
            'system_server: startup timing: install-restore elapsed_ms=13950 packages=14 slow=3',
            'system_server: startup timing: storage-sync elapsed_ms=80')
        [IO.File]::WriteAllText((Join-Path $timingSource 'system_server.log'), ($timingLog -join "`r`n"))
        $timingTarget = Join-Path $scratch 'timing-filtered'
        if (-not (Write-FilteredDiagnostics $timingSource $timingTarget $true)) { throw 'Startup timing omitted its file' }
        $timingFiltered = @([IO.File]::ReadAllText((Join-Path $timingTarget 'log-0001.txt')).Split("`n") |
            ForEach-Object { $_.TrimEnd("`r") } | Where-Object { $_ }) -join '|'
        if ($timingFiltered -cne ($timingLog -join '|')) { throw "Filtering changed startup timing: $timingFiltered" }
        # Exercise the protected collector boundary too; the ZIP and filtering
        # are production code. Actual UAC/native authentication runs in Windows.
        [IO.File]::WriteAllBytes($native, [byte[]]@())
        $protectedZip = Join-Path $scratch 'protected-filtered.zip'
        [void](Export-PanelDiagnostics $runtime $profile $protectedZip)
        $archive = [IO.Compression.ZipFile]::OpenRead($protectedZip)
        $protectedText = ''
        try {
            foreach ($entry in $archive.Entries) {
                if ($entry.FullName -notmatch '^(collection|log-[0-9]{4})\.txt$') { throw 'Protected raw filename reached ZIP' }
                $reader = [IO.StreamReader]::new($entry.Open())
                try { $protectedText += $reader.ReadToEnd() } finally { $reader.Dispose() }
            }
        } finally { $archive.Dispose() }
        if ($protectedText.Contains('SAFE_MARKER') -or -not $protectedText.Contains('protected win32=87')) {
            throw 'Protected collector output bypassed filtering or was lost'
        }
        Assert-FilteredCollectionReport $protectedZip @('Protected collection exit code: 0', 'Protected report: present')
        # Without the desktop files that fail filtering, only the protected
        # collector decides whether the export reports a complete collection.
        foreach ($leaf in @('invalid.log', 'oversized.log', 'embedded-nul.log')) { Remove-Item -LiteralPath (Join-Path $logs $leaf) -Force }
        if (-not (Export-PanelDiagnostics $runtime $profile (Join-Path $scratch 'protected-complete-filtered.zip'))) { throw 'A complete protected collection reported a partial export' }
        # A missing protected runtime service (a portable copy only extracted,
        # or updated from a release before 0.4.0) fails before any report. The
        # filtered report keeps the numeric code and the missing report, never
        # the collector's paths or messages.
        $script:NativeExportExit = 1060
        $script:NativeExportWrites = $false
        $serviceMissingZip = Join-Path $scratch 'service-missing-filtered.zip'
        if (Export-PanelDiagnostics $runtime $profile $serviceMissingZip) { throw 'A missing protected service reported a complete collection' }
        Assert-FilteredCollectionReport $serviceMissingZip @('Collection complete: False',
            'Protected collection exit code: 1060', 'Protected report: missing')
        # A report written but with a failing collector keeps both facts.
        $script:NativeExportExit = 5
        $script:NativeExportWrites = $true
        $partialProtectedZip = Join-Path $scratch 'protected-partial-filtered.zip'
        if (Export-PanelDiagnostics $runtime $profile $partialProtectedZip) { throw 'A failing protected collector reported a complete collection' }
        Assert-FilteredCollectionReport $partialProtectedZip @('Collection complete: False',
            'Protected collection exit code: 5', 'Protected report: present')
        # Free text cannot enter the rebuilt report through its parameters.
        $emptySource = Join-Path $scratch 'empty-source'
        [void][IO.Directory]::CreateDirectory($emptySource)
        if (-not (Write-FilteredDiagnostics $emptySource (Join-Path $scratch 'good-facts') $false 1060 'missing')) { throw 'Valid protected collection facts were rejected' }
        foreach ($bad in @(@{ ProtectedExitCode = 1060; ProtectedReport = 'C:\Users\SAFE_MARKER' },
                           @{ ProtectedExitCode = 'C:\Users\SAFE_MARKER'; ProtectedReport = 'missing' })) {
            $rejected = $false
            try { [void](Write-FilteredDiagnostics $emptySource (Join-Path $scratch ('bad-' + [Guid]::NewGuid().ToString('N'))) $false @bad) } catch { $rejected = $true }
            if (-not $rejected) { throw 'Free text was accepted as a protected collection fact' }
        }
        $script:NativeExportExit = 1223
        $cancelledZip = Join-Path $scratch 'cancelled.zip'
        [IO.File]::WriteAllText($cancelledZip, 'unchanged')
        $cancelled = $false
        try { Export-PanelDiagnostics $runtime $profile $cancelledZip } catch [OperationCanceledException] { $cancelled = $true }
        if (-not $cancelled -or [IO.File]::ReadAllText($cancelledZip) -cne 'unchanged') { throw 'UAC cancellation replaced destination' }
        # Every ending reaches the waiting window as one result (issue #951):
        # a declined approval (1223 from runas) is Cancelled and writes
        # nothing, never an error and never a silent exit.
        $outcome = Invoke-PanelDiagnosticsExport $runtime $profile $cancelledZip
        if ($outcome.Outcome -cne 'Cancelled' -or [IO.File]::ReadAllText($cancelledZip) -cne 'unchanged') {
            throw 'A declined administrator approval must end as Cancelled without writing'
        }
        $script:NativeExportExit = 5
        $outcomeZip = Join-Path $scratch 'outcome-partial.zip'
        $outcome = Invoke-PanelDiagnosticsExport $runtime $profile $outcomeZip
        if ($outcome.Outcome -cne 'Partial' -or -not [IO.File]::Exists($outcomeZip)) { throw 'A partial collection must end as Partial with its archive' }
        $script:NativeExportExit = 0
        $outcomeZip = Join-Path $scratch 'outcome-complete.zip'
        $outcome = Invoke-PanelDiagnosticsExport $runtime $profile $outcomeZip 'Full'
        if ($outcome.Outcome -cne 'Complete' -or -not [IO.File]::Exists($outcomeZip)) { throw 'A complete collection must end as Complete with its archive' }
        $outcome = Invoke-PanelDiagnosticsExport $runtime $profile (Join-Path $scratch 'no such folder/failed.zip')
        if ($outcome.Outcome -cne 'Failed' -or -not $outcome.Message) { throw 'A failed export must end as Failed with its reason' }
        Remove-Item -LiteralPath $native
        # The background worker the waiting window polls loads the same file
        # and collects the same archive as a direct call.
        $packagedHelper = Join-Path $package 'gesher-diagnostics.ps1'
        $directZip = Join-Path $scratch 'direct.zip'
        $direct = Invoke-PanelDiagnosticsExport $runtime $profile $directZip
        $workerZip = Join-Path $scratch 'worker.zip'
        $worker = Start-PanelDiagnosticsExport $runtime $profile $workerZip 'Filtered' $packagedHelper
        if (-not $worker.Handle.AsyncWaitHandle.WaitOne(120000)) { throw 'The export worker did not finish' }
        $background = Receive-PanelDiagnosticsExport $worker
        if ($background.Outcome -cne $direct.Outcome -or -not [IO.File]::Exists($workerZip)) {
            throw "The export worker ended differently from a direct export: $($background.Outcome) $($background.Message)"
        }
        $names = foreach ($path in @($directZip, $workerZip)) {
            $archive = [IO.Compression.ZipFile]::OpenRead($path)
            try { (@($archive.Entries | ForEach-Object { $_.FullName }) | Sort-Object) -join '|' } finally { $archive.Dispose() }
        }
        if ($names[0] -cne $names[1]) { throw 'The export worker collected different files from a direct export' }
        $worker = Start-PanelDiagnosticsExport $runtime $profile (Join-Path $scratch 'unloadable.zip') 'Filtered' (Join-Path $scratch 'missing helper.ps1')
        [void]$worker.Handle.AsyncWaitHandle.WaitOne(120000)
        $background = Receive-PanelDiagnosticsExport $worker
        if ($background.Outcome -cne 'Failed' -or -not $background.Message) { throw 'A worker that cannot load must end as Failed' }
        # The message for each ending. Only the new cancelled message follows
        # the display language's reading order; the existing ones keep theirs.
        $script:Shown = [Collections.Generic.List[object]]::new()
        function Show-PanelDiagnosticsMessage([string] $Text, [string] $Buttons = 'OK', [string] $Icon = 'Information',
            [string] $Default = 'None', $Owner = $null, [bool] $InLanguageOrder = $false) {
            $script:Shown.Add([pscustomobject]@{ Text = $Text; Icon = $Icon; Owner = $Owner; InLanguageOrder = $InLanguageOrder })
        }
        $owner = [pscustomobject]@{ Name = 'wait window' }
        Show-PanelDiagnosticsOutcome ([pscustomobject]@{ Outcome = 'Complete'; Message = '' }) $owner
        if ($script:Shown.Count) { throw 'A complete export must show no message (Explorer selects the file)' }
        $expected = @(
            @('Partial', '', 'cp_logs_partial|', 'Warning', $false),
            @('Cancelled', '', 'cp_logs_cancelled|', 'Information', $true),
            @('Failed', 'disk full', 'cp_open_logs_failed|disk full', 'Error', $false))
        foreach ($case in $expected) {
            $script:Shown.Clear()
            Show-PanelDiagnosticsOutcome ([pscustomobject]@{ Outcome = $case[0]; Message = $case[1] }) $owner
            if ($script:Shown.Count -ne 1 -or $script:Shown[0].Text -cne $case[2] -or $script:Shown[0].Icon -cne $case[3] -or
                $script:Shown[0].InLanguageOrder -ne $case[4] -or
                -not [object]::ReferenceEquals($script:Shown[0].Owner, $owner)) {
                throw "The $($case[0]) export message changed"
            }
        }
        $script:GesherUiCatalog = Get-Content -LiteralPath (Join-Path $package 'ui-messages.json') -Raw -Encoding UTF8 | ConvertFrom-Json
        foreach ($key in @('cp_logs_export_wait_title', 'cp_logs_export_wait', 'cp_logs_cancelled')) {
            $texts = $script:GesherUiCatalog.messages.PSObject.Properties[$key].Value
            if (-not $texts -or -not $texts.en -or -not $texts.he -or $texts.he -notmatch '[\u0590-\u05FF]') { throw "Missing export text: $key" }
        }
        if ($script:GesherUiCatalog.messages.cp_logs_export_wait.en -notmatch 'shield' -or
            -not $script:GesherUiCatalog.messages.cp_logs_export_wait.he.Contains([string]::new([char[]]@(0x05D4, 0x05DE, 0x05D2, 0x05DF)))) {
            throw 'The waiting text must point to the flashing UAC shield'
        }
        # The path in the failure message stays one isolated run in either
        # reading order (cp_open_logs_failed wraps it in U+2068/U+2069).
        $failedText = $script:GesherUiCatalog.messages.cp_open_logs_failed
        foreach ($text in @($failedText.en, $failedText.he)) {
            if (-not $text.Contains([string][char]0x2068 + '{0}' + [char]0x2069)) { throw 'The export failure must isolate its path' }
        }
        # A window that cannot be built is logged in the Control Center log;
        # the export still starts, is awaited and its message shown (no owner).
        $realWaitWindow = ${function:New-PanelDiagnosticsWaitWindow}
        ${function:New-PanelDiagnosticsWaitWindow} = { throw 'fixture: no display' }
        $script:PanelDiagnosticsLogFile = Join-Path $scratch 'panel log/control-panel.log'
        try {
            $finished = @{ Calls = 0; Owner = 'unset'; Result = $null }
            $result = Wait-PanelDiagnosticsExport {
                $fake = [PowerShell]::Create()
                $null = $fake.AddScript("[pscustomobject]@{ Outcome = 'Partial'; Message = '' }")
                [pscustomobject]@{ PowerShell = $fake; Handle = $fake.BeginInvoke() }
            } { param($result, $owner) $finished.Calls++; $finished.Owner = $owner; $finished.Result = $result } 50
            if ($result.Outcome -cne 'Partial' -or $finished.Calls -ne 1 -or $null -ne $finished.Owner -or
                $finished.Result.Outcome -cne 'Partial') {
                throw 'Without the waiting window the export must still finish with its message'
            }
            $log = [IO.File]::ReadAllText($script:PanelDiagnosticsLogFile)
            if ($log -notmatch '(?m)^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d diagnostics waiting window: fixture: no display\r$') {
                throw "A waiting window that cannot be built must be logged: $log"
            }
            # A worker that cannot start ends as Failed, with its message.
            $finished = @{ Calls = 0; Owner = 'unset'; Result = $null }
            $result = Wait-PanelDiagnosticsExport { throw 'fixture: no runspace' } {
                param($result, $owner) $finished.Calls++; $finished.Result = $result
            } 50
            if ($result.Outcome -cne 'Failed' -or $result.Message -cne 'fixture: no runspace' -or $finished.Calls -ne 1) {
                throw 'A worker that cannot start must end as Failed with its message'
            }
        } finally {
            ${function:New-PanelDiagnosticsWaitWindow} = $realWaitWindow
            $script:PanelDiagnosticsLogFile = $null
        }
        $script:GesherUiLanguage = 'he'
        if ((Get-PanelDiagnosticsFlowDirection) -cne 'RightToLeft') { throw 'Hebrew export windows must read right to left' }
        $script:GesherUiLanguage = 'en'
        if ((Get-PanelDiagnosticsFlowDirection) -cne 'LeftToRight') { throw 'English export windows must read left to right' }
        if ($env:OS -eq 'Windows_NT') {
            Add-Type -AssemblyName PresentationFramework
            $script:GesherUiLanguage = 'he'
            $wait = New-PanelDiagnosticsWaitWindow
            if ($wait.FlowDirection -ne 'RightToLeft' -or $wait.Topmost -or -not $wait.ShowInTaskbar -or
                $wait.FindName('WaitText').Text -cne 'cp_logs_export_wait|' -or $wait.Title -cne 'cp_logs_export_wait_title|') {
                throw 'The waiting window must inform in the display language without covering a UAC prompt'
            }
            $wait.Close()
            $script:GesherUiLanguage = 'en'
            # The worker starts once, after the window rendered (so the window
            # never takes the focus from a UAC prompt that follows); the window
            # closes on every ending, after its message, and its result is the
            # worker's.
            foreach ($ending in @('Complete', 'Partial', 'Cancelled', 'Failed')) {
                $finished = @{ Result = $null; Owner = $null; Visible = $false; Starts = 0; Rendered = $false }
                $result = Wait-PanelDiagnosticsExport {
                    $finished.Starts++
                    # $wait is the waiting function's window (dynamic scope).
                    $finished.Rendered = ($wait -is [System.Windows.Window]) -and $wait.IsVisible
                    $fake = [PowerShell]::Create()
                    $null = $fake.AddScript("Start-Sleep -Milliseconds 600; [pscustomobject]@{ Outcome = '$ending'; Message = 'fixture' }")
                    [pscustomobject]@{ PowerShell = $fake; Handle = $fake.BeginInvoke() }
                } {
                    param($result, $owner)
                    $finished.Result = $result
                    $finished.Owner = $owner
                    if ($owner) { $finished.Visible = $owner.IsVisible }
                } 50
                if ($result.Outcome -cne $ending -or $finished.Result.Outcome -cne $ending) { throw "The waiting window lost the $ending result" }
                if ($finished.Starts -ne 1) { throw "The $ending export must start exactly once" }
                if ([Environment]::UserInteractive -and -not $finished.Rendered) {
                    throw "The $ending export must start only once the waiting window is shown"
                }
                if ([Environment]::UserInteractive -and (-not ($finished.Owner -is [System.Windows.Window]) -or -not $finished.Visible)) {
                    throw "The $ending message must come up over the visible waiting window"
                }
                if ($finished.Owner -and $finished.Owner.IsVisible) { throw "The waiting window stayed open after $ending" }
            }
        }
        # A filter initialization/execution failure cannot silently export raw.
        $missingHelper = Join-Path $scratch 'missing-filter'
        [void][IO.Directory]::CreateDirectory($missingHelper)
        $copiedDiagnostics = Join-Path $missingHelper 'gesher-diagnostics.ps1'
        Copy-Item -LiteralPath (Join-Path $package 'gesher-diagnostics.ps1') -Destination $copiedDiagnostics
        . $copiedDiagnostics
        $existing = Join-Path $scratch 'existing.zip'
        [IO.File]::WriteAllText($existing, 'keep existing archive')
        $failed = $false
        try { Export-PanelDiagnostics $runtime $profile $existing } catch { $failed = $true }
        if (-not $failed -or [IO.File]::ReadAllText($existing) -cne 'keep existing archive') { throw 'Filter failure overwrote destination or fell back to raw' }
    } finally { $env:USERNAME = $beforeUser }

} finally { Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue }
Write-Host 'PASS: full and default filtered ZIPs, credential/privacy patterns, multiline cuts and binary omission, preserved diagnostics, fail-closed export and unchanged source logs'
