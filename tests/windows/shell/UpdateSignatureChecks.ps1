param([string] $UpdaterPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-update.ps1'))

$ErrorActionPreference = 'Stop'
# Exercise the production Authenticode check (WinVerifyTrust through the open
# installer handle) and the handle lock on real Windows files. Only the publisher
# policy is replaced, so that a real signer can play the pinned publisher.
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'Update signature checks require Windows.' }
. $UpdaterPath
$productionPolicy = ${function:Get-GesherUpdatePublisherPolicy}
$script:Policy = $null
function Get-GesherUpdatePublisherPolicy { if ($script:Policy) { $script:Policy } else { & $productionPolicy } }
$script:Checks = 0
function Assert-Signature([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
    $script:Checks++
}
function Open-Verified([string] $Path) { [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) }
function Get-Verdict([string] $Path) {
    $stream = Open-Verified $Path
    try { return Get-GesherUpdateSignature -Path $Path -Stream $stream } finally { $stream.Dispose() }
}
function Get-Rejection([string] $Path) {
    $stream = Open-Verified $Path
    try { Assert-GesherUpdatePublisher -Path $Path -Stream $stream; return $null }
    catch { return (Get-GesherUpdateProvenanceReason $_) }
    finally { $stream.Dispose() }
}
# WinVerifyTrust results that mean the revocation status could not be obtained.
$revocationUnknown = @(0x80092013, 0x800B010E) | ForEach-Object { [int]$_ }

$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$work = Join-Path $tempRoot ('gesher update signatures ' + [char]0x05E9 + ' ' + [guid]::NewGuid())
$null = New-Item -ItemType Directory -Path $work
$certificate = $null
try {
    # An unsigned PE and a non-PE file are unsigned, and admitted only while the
    # installed policy requires no signature.
    $unsigned = Join-Path $work 'unsigned-fixture.dll'
    Add-Type -OutputAssembly $unsigned -TypeDefinition 'public static class GesherUnsignedUpdateFixture {}'
    $verdict = Get-Verdict $unsigned
    Assert-Signature ($verdict.Status -ceq 'Unsigned' -and $verdict.Code -eq [int]0x800B0100) ('Unsigned PE verdict: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
    Assert-Signature ($null -eq (Get-Rejection $unsigned)) 'The shipped policy refused an unsigned installer before releases are signed'
    $text = Join-Path $work 'not-a-program.bin'
    [IO.File]::WriteAllText($text, 'not a program')
    Assert-Signature ((Get-Verdict $text).Status -ceq 'Unsigned') 'A non-PE file was not reported as unsigned'
    $pinned = [pscustomobject]@{ SignatureRequired = $true; RequireTimestamp = $true; Publishers = @(@{ Subject = 'CN=Gesher Fixture Publisher, O=Gesher Fixture Publisher, C=IL' }) }
    $script:Policy = $pinned
    Assert-Signature ((Get-Rejection $unsigned) -ceq 'Unsigned') 'An unsigned installer was admitted where a signature is required'
    $script:Policy = $null

    # A real embedded Authenticode signature from the host: the first trusted,
    # timestamped Windows binary with an embedded (not catalog) signature.
    $signed = $null
    foreach ($candidate in @("$env:WINDIR\explorer.exe", "$env:WINDIR\System32\WindowsPowerShell\v1.0\powershell.exe") +
        @(Get-ChildItem -LiteralPath "$env:WINDIR\System32" -Filter '*.exe' -File -ErrorAction SilentlyContinue | Select-Object -First 200 | ForEach-Object FullName)) {
        if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
        $verdict = Get-Verdict $candidate
        if ($verdict.Status -ceq 'Trusted' -and $verdict.Timestamped) { $signed = $candidate; break }
        if ($verdict.Status -ceq 'Invalid' -and $revocationUnknown -contains $verdict.Code) {
            # Fail closed: an unknown revocation status rejects the installer.
            Assert-Signature ((Get-Rejection $candidate) -ceq 'Signature') 'An unknown revocation status admitted a signed file'
            Write-Host ('INFO: revocation status unavailable for {0} (0x{1:X8}); rejected as required' -f $candidate, $verdict.Code)
        }
    }
    Assert-Signature ($null -ne $signed) 'No embedded, trusted and timestamped Windows signature was found to verify'
    $verdict = Get-Verdict $signed
    $chain = @($verdict.ChainThumbprints)
    Assert-Signature ($verdict.Subject -and $chain.Count -ge 2 -and ($chain | Where-Object { $_ -cnotmatch '\A[0-9A-F]{40}\z' }).Count -eq 0) 'The trusted signer identity or chain was not reported'
    $reference = Get-AuthenticodeSignature -LiteralPath $signed
    Assert-Signature ($reference.SignerCertificate.Thumbprint -ceq $chain[0]) 'WinVerifyTrust reported a different signer from Windows'
    "INFO: real signer $signed : $($verdict.Subject), root $($chain[-1])"
    Assert-Signature ($null -eq (Get-Rejection $signed)) 'A trusted signature was refused while no publisher is pinned'
    $script:Policy = [pscustomobject]@{ SignatureRequired = $true; RequireTimestamp = $true; Publishers = @(@{ Subject = $verdict.Subject; RootThumbprints = @($chain[-1]) }) }
    Assert-Signature ($null -eq (Get-Rejection $signed)) 'The pinned publisher and root were refused'
    $script:Policy = [pscustomobject]@{ SignatureRequired = $true; RequireTimestamp = $true; Publishers = @(@{ Subject = $verdict.Subject; RootThumbprints = @('F' * 40) }) }
    Assert-Signature ((Get-Rejection $signed) -ceq 'Publisher') 'A signature chaining to another root was admitted'
    $script:Policy = $pinned
    Assert-Signature ((Get-Rejection $signed) -ceq 'Publisher') 'A trusted signature from another publisher was admitted'
    $script:Policy = $null

    # Bytes changed after signing: WinVerifyTrust rejects the digest.
    $tampered = Join-Path $work 'tampered.exe'
    $bytes = [IO.File]::ReadAllBytes($signed)
    $bytes[[int]($bytes.Length / 3)] = $bytes[[int]($bytes.Length / 3)] -bxor 0xFF
    [IO.File]::WriteAllBytes($tampered, $bytes)
    $verdict = Get-Verdict $tampered
    Assert-Signature ($verdict.Status -ceq 'Invalid') ('A modified signed file was not invalid: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
    Assert-Signature ((Get-Rejection $tampered) -ceq 'Signature') 'A modified signed file was admitted'

    # A signature from a certificate that does not chain to a trusted root.
    $certificate = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=Gesher Untrusted Update Fixture' -CertStoreLocation 'Cert:\CurrentUser\My' -NotAfter (Get-Date).AddDays(1)
    $selfSigned = Join-Path $work 'self-signed.dll'
    Copy-Item -LiteralPath $unsigned -Destination $selfSigned
    $null = Set-AuthenticodeSignature -LiteralPath $selfSigned -Certificate $certificate -HashAlgorithm SHA256
    $verdict = Get-Verdict $selfSigned
    Assert-Signature ($verdict.Status -ceq 'Invalid' -and $verdict.Code -eq [int]0x800B0109) ('An untrusted self-signed file was not rejected as CERT_E_UNTRUSTEDROOT: {0} 0x{1:X8}' -f $verdict.Status, $verdict.Code)
    Assert-Signature ((Get-Rejection $selfSigned) -ceq 'Signature') 'An untrusted signature was admitted under the shipped policy'

    # The verified handle keeps the file from being modified, replaced, renamed
    # or deleted until it is closed (after CreateProcess has opened the image).
    $locked = Join-Path $work 'locked'
    $null = New-Item -ItemType Directory -Path $locked
    $installer = Join-Path $locked 'gesher-setup-0.2.0.exe'
    Copy-Item -LiteralPath $unsigned -Destination $installer
    $stream = Open-Verified $installer
    try {
        $null = Get-GesherUpdateSignature -Path $installer -Stream $stream
        foreach ($attempt in @(
            @{ Name = 'write'; Action = { ([IO.File]::Open($installer, 'Open', 'ReadWrite', 'ReadWrite')).Dispose() } },
            @{ Name = 'delete'; Action = { [IO.File]::Delete($installer) } },
            @{ Name = 'rename'; Action = { [IO.File]::Move($installer, (Join-Path $locked 'other.exe')) } },
            @{ Name = 'replace'; Action = { [IO.File]::Copy($text, $installer, $true) } },
            @{ Name = 'directory rename'; Action = { [IO.Directory]::Move($locked, (Join-Path $work 'moved')) } })) {
            $blocked = $false
            try { & $attempt.Action } catch { $blocked = $true }
            Assert-Signature $blocked "The verified installer could be changed while locked: $($attempt.Name)"
        }
    } finally { $stream.Dispose() }
    Assert-Signature ((Get-FileHash -LiteralPath $installer).Hash -ceq (Get-FileHash -LiteralPath $unsigned).Hash) 'The locked installer bytes changed'
    "PASS: update publisher verification contracts ($script:Checks checks)"
} finally {
    if ($certificate) { Remove-Item -LiteralPath ("Cert:\CurrentUser\My\" + $certificate.Thumbprint) -Force -ErrorAction SilentlyContinue }
    $parent = [IO.Path]::GetFullPath((Split-Path $work)).TrimEnd([IO.Path]::DirectorySeparatorChar)
    if ($parent -ne $tempRoot.TrimEnd([IO.Path]::DirectorySeparatorChar)) { throw 'Unexpected signature test cleanup path' }
    if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
}
