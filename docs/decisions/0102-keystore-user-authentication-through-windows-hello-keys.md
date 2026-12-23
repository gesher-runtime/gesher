# 0102: AndroidKeyStore keys that require user authentication, released by a Windows Hello key (auth track)

Status: proposed (design, phase 3 of [ADR 0091](0091-biometric-and-device-credential-via-windows-hello.md));
the maintainer's decisions on its three questions, and on an administrator's password reset
and a declined setup after step 3, are recorded (2026-12-22), and the probe has been run on
a real Windows Hello machine.
Scope approved by the maintainer: keys an app marks as requiring user authentication are
protected by a Windows Hello key and released only after a fresh Windows Hello confirmation
(fingerprint or PIN), for that operation or within the key's validity duration; no prompt
when an app loads; existing keys stay as they are, with no migration; losing Windows Hello
(reset, TPM cleared) loses those keys; the DPAPI store of every other key is unchanged.
Implemented so far: the manual probe `tests/biometrics/hello_key_probe.cc` (step 1), the
native KeyCredential backend with its JNI and Java backend (step 2,
`compat/devices/hello_key_win.cc`, `WindowsHelloKeys`), and the root (`GKR1`) in the system
server with `auth`'s four transactions, which no app calls yet and no prompt confirms yet
(step 3, `HelloKeyRoot`, `UserAuthReleases`, `UserAuthKeys`).

## Context

Banking apps log in with a key created with `setUserAuthenticationRequired(true)` (or
`setUserAuthenticationParameters(timeout, AUTH_BIOMETRIC_STRONG | AUTH_DEVICE_CREDENTIAL)`)
and a `BiometricPrompt.CryptoObject`: `Cipher.init` with that key, `BiometricPrompt.authenticate(crypto, ...)`,
then `doFinal` once the prompt succeeds. Before showing fingerprint login they check
`BiometricManager.canAuthenticate(BIOMETRIC_STRONG)`.

Gesher today (docs/keystore.md, ADR 0091 decisions 5 and 10, ADR 0100 "Never a key"):

- the software keystore refuses keys requiring authentication with Android's
  "Secure lock screen must be enabled ..." / "At least one biometric must be enrolled ..."
  (`AndroidKeyStoreSecretKeys.checkUserAuthentication`);
- `CryptoObject.getOpId()` throws in the app, because Gesher's SPIs are not
  `KeyStoreCryptoOperation`s; `AuthService` and `FingerprintService` refuse `operationId != 0`
  with `HW_UNAVAILABLE`;
- the fingerprint reader is Class 2 (`BIOMETRIC_WEAK`), so `canAuthenticate(BIOMETRIC_STRONG)`
  is `BIOMETRIC_ERROR_NO_HARDWARE` (insufficient strength);
- `getAuthenticatorIds()` is empty and `getLastAuthenticationTime` answers
  `BIOMETRIC_NO_AUTHENTICATION`;
- the protected runtime (private service identity) offers no credential at all.

Closed PR #794 (`AuthGate`, `keywrap_win`, ADR "0099-tpm-keystore-wrap" on its branch)
wrapped the whole store under a Platform Crypto Provider key unwrapped once per process,
and gated auth-bound keys on a timestamp from `auth`. It was rejected because it wrapped
every keystore and because nothing bound a key's release to a confirmation: the timestamp
gate was software alone and the TPM unwrap happened once, without a Hello prompt. What is
reused from it: run-time loading of the Windows DLLs, an AES-GCM envelope that fails closed
and preserves bytes it cannot open, `SystemClock.elapsedRealtime()` as the cross-process
clock for authentication times, and the contract-test fixtures for `operationId` routing.

## Android contracts (android-16.0.0_r4, `platform/frameworks/base`)

- `BiometricPrompt.CryptoObject.getOpId()` and `FingerprintManager.CryptoObject` call
  `AndroidKeyStoreProvider.getKeyStoreOperationHandle(primitive)`: it takes the `Signature`,
  `Mac`, `Cipher` or `KeyAgreement`'s current SPI, throws `IllegalStateException` if it is
  not initialized and `IllegalArgumentException` unless it implements
  `android.security.keystore.KeyStoreCryptoOperation` (`long getOperationHandle()`, @hide).
- `AndroidKeyStoreCipherSpiBase.ensureKeystoreOperationInitialized` creates the keystore2
  operation at `init`; `KeyStoreCryptoOperationUtils.getOrMakeOperationChallenge` returns
  keystore2's challenge when the key needs authentication for this operation, after
  `canUserAuthorizationSucceed(key)` (the key's secure ids still include the root SID or
  every current biometric SID, else `KeyPermanentlyInvalidatedException` at `init`), and a
  random long otherwise. So every keystore primitive has a nonzero handle.
- A per-use key (`timeout == 0`) initializes without authentication; the data calls fail
  until an auth token whose challenge is the operation's handle arrives:
  `Cipher.doFinal` → `IllegalBlockSizeException` caused by `KeyStoreException`
  (`KM_ERROR_KEY_USER_NOT_AUTHENTICATED`), `Signature.sign` → `SignatureException`,
  `Mac.doFinal` → `ProviderException("Keystore operation failed")`. A primitive reused after
  `doFinal` starts a new operation, which needs a new token.
- A timeout key (`timeout > 0`) is authorized by any auth token of an allowed type younger
  than the timeout; without one, `init` throws `UserNotAuthenticatedException`
  (`getInvalidKeyException`: `KM_ERROR_KEY_USER_NOT_AUTHENTICATED`).
- `KeyStore2ParameterUtils.addSids`: `STRONG | DEVICE_CREDENTIAL` binds the root SID (it
  survives biometric changes); `STRONG` alone binds every current biometric SID when
  `isInvalidatedByBiometricEnrollment()` (the default), else the root SID; generation with
  `STRONG` throws `IllegalStateException("At least one biometric must be enrolled ...")`
  when `getAuthenticatorIds()` is empty. `ALLOW_WHILE_ON_BODY` needs a timeout and is
  ignored by a device without an on-body sensor.
- `KeyInfo`: `isUserAuthenticationRequired`, `getUserAuthenticationType`,
  `getUserAuthenticationValidityDurationSeconds`,
  `isUserAuthenticationRequirementEnforcedBySecureHardware`,
  `isUserAuthenticationValidWhileOnBody`, `isInvalidatedByBiometricEnrollment`.
- ADR 0091's tables hold for `canAuthenticate`, the prompt's callbacks and
  `KeyguardManager`.

## Windows mechanisms compared

All three were checked against Microsoft's reference pages and, where those are silent,
against two shipping users of the API (Chromium's `crypto/user_verifying_key_win.cc` and
KeePassXC's `src/quickunlock/WindowsHello.cpp`).

**(a) `Windows.Security.Credentials.KeyCredentialManager`** (documented, Windows 10 1507+).
`IsSupportedAsync` (no UI); `RequestCreateAsync(name, FailIfExists | ReplaceExisting)`
creates an RSA-2048 Windows Hello key for the current user (shows Windows Hello's prompt);
`OpenAsync(name)` opens it without UI; `KeyCredential.RetrievePublicKey` (no UI);
`RequestSignAsync(buffer)` shows Windows Hello's own prompt — fingerprint, face or PIN,
whatever the user set up — on every call and returns a signature; `DeleteAsync`. The key
lives in the Windows Hello (NGC) container, in the TPM when there is one. A Windows Hello
reset or PIN reset deletes the container: `OpenAsync` then answers `NotFound`.
- It signs only: no decrypt. A wrapping secret must be derived from a signature, which
  requires a deterministic signature. Microsoft's class page says "PKCS #1 RSA PSS with
  SHA256" (PSS is randomized), while Chromium selects only `RSA_PKCS1_SHA256` for these
  keys and KeePassXC derives its database key as SHA-256 of the signature of a stored
  challenge, which would never decrypt again with PSS. Measured (`hello_key_probe sign`,
  Windows build 10.0.26300, see the validation plan): two signatures of one challenge were
  byte-identical and verify as PKCS#1 v1.5 SHA-256, not as PSS. That is one machine, so
  the root checks it again on every machine where it is created (decision 1).
- Desktop owner window: Windows builds before the 28000-series SDK offer no owner for
  `RequestCreateAsync`/`RequestSignAsync`; Chromium and KeePassXC find the
  "Credential Dialog Xaml Host" window and bring it to the front. The 28000-series
  reference (prerelease) adds `KeyCredentialManager.RequestCreateForWindowAsync(WindowId, ...)`,
  `KeyCredential.RequestSignForWindowAsync(WindowId, IBuffer)`,
  `RequestDeriveSharedSecretAsync(WindowId, message, encryptedRequest)` and a
  `KeyCredentialCacheConfiguration`, which are the direct fit once released. On build
  26300 the probe's credential lists, besides `IKeyCredential` {9585EF8D-...} and
  `IWeakReferenceSource`, two interfaces Microsoft's published headers do not name yet
  ({3B7C5E09-7B72-5A05-B2F0-7119CA3FD5DF} and {050DEB3B-B19C-4635-9DF6-5650D66C62B1});
  they may be the window-owned ones. Gesher uses none of them until their definitions are
  published; until then it uses the plain calls and brings the dialog to the front.
- The prompt's text is Windows' own; the app's title is not shown.

**(b) NCrypt with the Microsoft Passport Key Storage Provider** (`MS_NGC_KEY_STORAGE_PROVIDER`).
KeyCredentialManager's keys are NGC keys in this provider (visible with
`certutil -csp "Microsoft Passport Key Storage Provider" -user -key`). Opened or created
directly through NCrypt, a key accepts `NCRYPT_WINDOW_HANDLE_PROPERTY` (owner) and
`NCRYPT_USE_CONTEXT_PROPERTY` (the prompt's text), and RSA-OAEP `NCryptDecrypt`, so the
public part can wrap silently and only the unwrap prompts. But a per-use prompt needs the
undocumented `NgcCacheType` property (known only from `cryptngc.dll` strings and the
KeePassWinHello plugin; Microsoft Q&A 2100684 has no answer), and creating NGC keys
directly is not a documented third-party path. A Windows update can change either
without notice.

**(c) A TPM key in the Microsoft Platform Crypto Provider with `NCRYPT_UI_POLICY`**.
The UI policy is a key-specific password (CryptUI's "strong key protection"), not Windows
Hello: no fingerprint, a second secret for the user, and providers may refuse the policy
(`NTE_NOT_SUPPORTED`, as PR #794 found). Not invalidated by a Hello reset. Rejected.

| | (a) KeyCredentialManager | (b) NGC through NCrypt | (c) PCP + UI policy |
|---|---|---|---|
| Fingerprint or PIN, Windows Hello's prompt | yes | yes | no (key password) |
| Prompt on every use | yes (documented "prompts the user") | only with undocumented `NgcCacheType` | password each use |
| Silent wrap of a new key | no (sign only): needs the root design below | yes (public-key encrypt) | yes |
| No prompt at load / open | yes (`OpenAsync`) | yes | yes |
| Owner window, own text | 28000+ only (prerelease); text fixed | yes, yes | yes |
| Survives reboot | yes | yes | yes |
| Lost on Hello reset / TPM clear | yes | yes | TPM clear only |
| Documented for desktop apps | yes | no | yes |
| Service account (protected runtime) | no Hello container | no | possible, but no Hello |

**Recommendation: (a)**, documented and in production use for exactly this (Chromium's
user-verifying keys, KeePassXC's quick unlock), with Microsoft adding window-owned and
derive variants. Its one gap, no silent wrap, is closed by a per-user root below. The
probe confirmed it on a real machine: one prompt to create, none to open, one prompt per
signature, and deterministic PKCS#1 v1.5 signatures. Where a machine signs otherwise, the
root is refused there (decision 1) rather than switched to (b): (b) stays the fallback to
consider only if such machines turn up, without changing the key envelope's contract.

## Decision

### 1. One Windows Hello root per Windows user, used by the system server

- The system server (desktop identity) owns one KeyCredential, `Gesher keystore <random id>`,
  and a root file in its own data directory (`GKR1`, sealed with DPAPI like other Gesher
  data): the credential name, `rootId` = SHA-256 of the credential's public key (SPKI), a
  random 32-byte challenge `c`, a P-256 public key `R`, and the P-256 private key `r`
  encrypted with AES-256-GCM under `HKDF-SHA256(sig(c), "gesher root v1")`, where `sig(c)` is
  the KeyCredential's signature of `c`.
- Unwrapping `r` needs a Windows Hello prompt (`RequestSignAsync(c)`); nothing else does.
  `r` is wiped after use (section 3 says how long a timeout window keeps it).
- The root is created the first time any app generates an auth-bound key while none exists
  (or the existing one is gone): `RequestCreateAsync` plus the first `RequestSignAsync`,
  owned by the app's window. Both prompted on the probe machine; whether a sign right after
  the create, in the same process, reuses the creation's confirmation is not measured yet
  (validation plan). So the setup is one prompt, or two in a row if Windows does not reuse
  that confirmation (to be measured). These are the only prompts not asked for by an
  authentication; the maintainer accepted that the setup appears automatically at that
  first generation, with no Gesher setting ahead of time (maintainer decision 2). `R` is
  public to every app of the user.
- **A setup the user cancels is not shown again by itself** (maintainer decision 5). When
  the user cancels Windows Hello's dialog for the create or the first signature
  (`UserCanceled`, not the requesting process's death), that request ends `CANCELED` and the
  decline is remembered in `data/system/keystore-root-declined` (logged as
  `auth.hello-key.root-setup-declined`). The decline is global for the Windows user, as
  Android's missing screen lock is for the device: while it is remembered and no root
  exists, a generation from any app gets `DECLINED` without a prompt and fails as on a
  phone without a secure lock screen (section 4), and the root is not creatable for
  section 5 (no `STRONG`). The setup is offered again when an app opens Android's
  screen-lock or biometric setup (`Settings.ACTION_SECURITY_SETTINGS`,
  `ACTION_BIOMETRIC_ENROLL`, `ACTION_FINGERPRINT_ENROLL`,
  `DevicePolicyManager.ACTION_SET_NEW_PASSWORD`), which Gesher answers with Windows'
  sign-in options: that is how Android's apps send the user to set up what their keys
  need, and the next generation shows the setup again. A root that is made clears the
  decline before its record is written, and a root found usable clears one left behind. A
  request that started its creation checks the refusal and the decline again under the
  root's lock, so a creation that the user canceled just before cannot be followed by a
  second prompt. There is no separate Gesher setting for it (maintainer decision 2).
  Known limits (follow-ups): a cancel is counted as a decline whenever the requesting
  process is still alive, also when the user closed the app's window rather than the
  dialog (Gesher cannot cheaply tell whether that window still existed when the dialog
  ended; the Windows Hello key natives would have to report it); and Windows Hello being
  removed and set up again, or a finger enrolled, does not clear the decline, because
  Gesher does not observe Windows Hello's availability or enrollment changes (it asks
  Windows at each request); an app that sends the user to the biometric enrollment does.
- **The signature must be deterministic, checked at creation.** Before anything is
  wrapped, the system server verifies that first signature `sig(c)` as RSA PKCS#1 v1.5
  with SHA-256 against the credential's public key (the SPKI `RetrievePublicKey` returns).
  PKCS#1 v1.5 is deterministic, so a signature that verifies this way is the one every
  later `RequestSignAsync(c)` returns, and this costs no second prompt (signing `c` twice
  and comparing would prove the same with one more prompt). The probe measured exactly
  this on build 26300, but that is one machine. When the signature does not verify as
  PKCS#1 v1.5 (PSS, which is randomized, or anything else), the system server refuses the
  root: it deletes the credential it just created, writes no `GKR1`, and logs the stable
  stage `auth.hello-key.root-signature-not-pkcs1` with the Windows build. Auth-bound keys
  then stay unavailable on that machine (today's refusals at generation) and the reader is
  never reported `BIOMETRIC_STRONG` (section 5). The refusal is remembered with the
  Windows build number, so later generations fail without a prompt until the build
  changes, when one new attempt is made.
- A root that verified at creation but whose signature changes later (a Windows update)
  is caught by the AES-GCM tag on `r`: the unwrap fails closed, is logged as
  `auth.hello-key.root-unwrap-failed`, and is treated as a lost root (below).
- Root lost: `OpenAsync` answers `NotFound`, or the credential's public key no longer hashes
  to `rootId`, or the `GKR1` record can never be read again (malformed, or its DPAPI seal
  damaged), or, under the rule below and only on a local account, DPAPI answers
  `NTE_BAD_KEY_STATE` for the record (an administrator reset the Windows user's password,
  maintainer decision 4). Every auth-bound
  key of that root is then permanently invalid, as Android's
  `KeyPermanentlyInvalidatedException`; a new root is created at the next auth-bound key
  generation. A root that cannot be checked right now (Windows Hello, the file or DPAPI
  failing for the moment) is not lost: its keys are unavailable until it can be, and it is
  never replaced meanwhile.
- **`NTE_BAD_KEY_STATE` is lost only on a local account, and only when it lasts.** After an
  administrator resets a local account's password, DPAPI no longer opens what the old
  password protected, and the Windows Hello key fails the same way. Apps delete their keys
  on `KeyPermanentlyInvalidatedException`, so a wrong "lost" would lose the user's data. So:
  - Only a local account of this computer is ever declared lost: its SID (`S-1-5-21-...`)
    is in the computer's own account domain (`LsaQueryInformationPolicy`'s
    `PolicyAccountDomainInformation`), which also covers a local account signed in with a
    Microsoft account (counted as local; what it answers after a reset is still to be
    measured, section 7). A **domain account** (an `S-1-5-21-...` SID of another domain, or
    of the computer's primary domain, `PolicyPrimaryDomainInformation`: on a domain
    controller the account domain is the domain itself) is never declared lost: DPAPI's
    domain backup key (MS-BKRP) keeps a domain user's DPAPI data across an administrator's
    reset, so a lasting `NTE_BAD_KEY_STATE` there is the domain's infrastructure failing (a
    domain controller out of reach over a VPN, a site with only a read-only domain
    controller), not the reset. An **Entra ID account** (`S-1-12-1-...`) is never declared
    lost until what it answers after a reset is measured (section 7). An account whose kind
    cannot be told is never declared lost either. For these the root stays `UNAVAILABLE` for
    as long as DPAPI answers so, logged as `auth.hello-key.root-bad-key-state-not-local`
    with the kind of account; their keys are back whenever DPAPI opens the record again, and
    a Windows Hello reset (`NotFound`) still loses the root as on any account. The kind of
    account is read from the system server's token and the local LSA only (no network, no
    domain controller), once per process and never under the root's lock
    (`HelloKeyRoot.Dpapi` as its `Account`: `nativeAccountKind` in `account_crypto.c`).
  - On a local account, DPAPI answering `NTE_BAD_KEY_STATE` for the record (logged as
    `auth.hello-key.root-bad-key-state`, once per process and record, not at every call;
    again only if it fails anew after its remembered failure was forgotten) is
    `UNAVAILABLE`, never cached as lost, and checked again at every call, until both of
    these hold: (i) a fresh seal and open of a probe with the user's current DPAPI key
    succeeds; (ii) the same record (its SHA-256) already failed so in another Windows logon
    session, remembered in `data/system/keystore-root-bad-key-state` with the session, and
    forgotten whenever the record opens again. A failure remembered for another record
    (another hash) is replaced by this record's, with this session, and counts for nothing.
    Then the root is lost (logged as `auth.hello-key.root-bad-key-state-lost`). A failure
    that cannot be remembered is never lost. Under this rule a real reset on a local account
    is recognized from the next sign-in after the one in which it was first seen, not at
    once.
  - The logon session is the system server's token's `AuthenticationId`, read once per
    process (`nativeLogonSession`), so a session Windows gives only after a first failed
    read does not count as a second one. Under UAC one sign-in has two tokens (the filtered
    and the elevated one), each with its own `AuthenticationId`; the smaller of the token's
    and its linked token's (`TokenLinkedToken`) is used, so a system server started
    elevated and one started without elevation in the same sign-in count as one session.
    A process to which Windows gives no session never declares the record lost (it stays
    `UNAVAILABLE`, as on an account whose kind cannot be told) and remembers nothing: two
    of its starts within one sign-in cannot be told from two sign-ins.
  - Windows Hello answering `NTE_BAD_KEY_STATE` (`OpenAsync`, or an unwrap's
    `RequestSignAsync`) reads the record again through DPAPI, uncached, and the rules above
    decide: while DPAPI still opens the record it is Windows Hello failing for the moment
    (`UNAVAILABLE`, nothing deleted). An answer about a record that another call has read
    again meanwhile decides nothing (`UNAVAILABLE`). Each is logged as
    `auth.hello-key.root-bad-key-state` once per process and credential.
  - Nothing of a lost root is deleted before the user went through the new setup: a record
    DPAPI declared lost is copied to `data/system/keystore-root.sealed.unreadable-<hash>`
    (the first 16 hex digits of its SHA-256; records set aside earlier are kept, never
    overwritten, and the same bytes already kept under that name are enough) at the
    generation that creates the new root, before its prompts: only bytes whose SHA-256 is
    the lost record's, through a synced temporary file in the same directory, moved to that
    name without replacing anything. If it cannot be copied (the name holds other bytes, the
    write fails), no setup is shown and the generation is `UNAVAILABLE`, so the user is
    never prompted for a root that could not be written. If the file no longer holds the
    record declared lost (another SHA-256: written since), it is not copied under that
    name: it stays, the declaration is forgotten, the generation is `UNAVAILABLE` without a
    prompt and the file is read again at the next call. Neither file is read past the
    largest record (64 KiB): a larger one is not the record declared lost. The record's own
    file is never moved: it stays until the new root's record replaces it, and only after
    the file and the copy are checked again (still the lost record, or no file; the copy
    still its bytes). So a setup that ends without a new root (the user cancels or declines
    it, Windows Hello fails or refuses it, the new record is not written), or a system
    server that is killed during it (a logoff or shutdown), leaves the record where the
    next system server reads it again under the rule above (should the declaration have
    been wrong, the root is back); in this process it stays lost. A record another system
    server writes during the setup is not overwritten: the file is checked again just
    before it is replaced, and if it changed the new root is not written (`UNAVAILABLE`,
    its credential deleted); a setup that ends without one reads that file again at the
    next call. Only a record that lands in the short window between that check and the
    rename that replaces the file (the new record's seal and write) could still be
    replaced; that needs two system servers to finish two confirmed Windows Hello setups
    within milliseconds. A credential
    whose name is known (a public key that changed) is deleted only once the new root
    exists, and is kept when the new record cannot be written. A record DPAPI declared lost
    has normally never been opened by the running system server (the rule needs a failure in
    an earlier logon session), so its credential's name is not known: it stays in the user's
    Windows Hello container (a known leftover, one per such loss). Only when the running
    system server opened that record before, and another one in another logon session had
    already remembered its failure, is its credential named and deleted after the new root.

### 2. Auth-bound keys: a new envelope, only for them

- Generation and `KeyStore.setEntry` with authentication run in the app's provider as
  today, then: ask `auth` for `(rootId, R)` (Gesher extension transaction, section 4), make
  an ephemeral P-256 pair `(e, E)`, `KEK = HKDF-SHA256(ECDH(e, R), salt = rootId,
  info = "gesher user-auth v1" ‖ package ‖ key UUID ‖ policy)`, encrypt the key material
  with AES-256-GCM (AAD: the same info and the stored authorization), wipe `e`, `KEK` and
  the material. `policy` is the authentication type, the validity seconds, the
  invalidated-by-enrollment flag and, when that flag binds, the authenticator id
  (section 5). No prompt (except the one-time root creation).
- The entry is stored as a `GKU1` record (rootId, policy, `E`, nonce, ciphertext) inside the
  existing GKP1/DPAPI store. The inner store format becomes `GKS7` only while the store
  holds such a key, as GKS5 is written only while a usage count exists; a store without
  one keeps writing GKS6 and stays readable by earlier versions. Other entries are
  untouched.
- Releasing: the system server, after the confirmation section 3 requires, computes
  `ECDH(r, E)` with the same HKDF info and returns only that key's `KEK` to the calling
  process. Because the policy, package and key UUID are inside the HKDF info, a process
  that lies about any of them gets a key that does not decrypt (`KeyPermanentlyInvalidatedException`);
  the system server checks the package against the caller's uid and the policy against
  the confirmation before deriving.
- The app decrypts the material for that operation only and wipes it after `doFinal`,
  `sign`, `generateSecret` or abandonment. Public-key operations stay ordinary software
  operations, as today.

### 3. Operations, the operation handle and timeouts

- Every Gesher keystore SPI (Cipher, Signature, Mac, KeyAgreement) implements
  `KeyStoreCryptoOperation`. A key without authentication answers a random nonzero handle,
  as Android, so `CryptoObject` works with any keystore key.
- **Per-use key** (`timeout == 0`): `init` checks the stored authorization as today,
  checks the root and the authenticator id (else `KeyPermanentlyInvalidatedException`, as
  `canUserAuthorizationSucceed`) and registers `(package, key id, GKU1 policy, E)` with
  `auth`, which draws a nonzero handle for it. No key material is in the process yet.
  The first data call redeems the handle: `auth` returns the `KEK` once, only if a
  confirmation for that handle and caller succeeded, and forgets it. Before a
  confirmation, the data calls fail with Android's exceptions (above). Reuse after
  `doFinal` draws a new handle and needs a new confirmation. A confirmed handle not
  redeemed is dropped when the process dies or after 5 minutes.
- **Timeout key** (`timeout > 0`): `init` asks `auth` for the `KEK`; it is returned when a
  confirmation of an allowed type for this app is younger than the key's timeout, else
  `init` throws `UserNotAuthenticatedException`. A confirmation that should open such a
  window must have unwrapped `r` (section 6); the system server keeps `r` in memory only
  while a window of that app can still be used (at most the longest validity duration,
  among that app's timeout keys it has seen, that allows the confirmation's type), then
  wipes it. It keeps those validities per package and type in `data/system` (not `r`, not
  the confirmations), so the first confirmation after a restart of the system server opens
  a window as on Android, and forgets them when the package is removed or its data is
  cleared. The app's provider
  shows a new timeout key to `auth` with one `RELEASE` right after generating it (answered
  `NOT_AUTHENTICATED` unless a window is already open), so that a confirmation right after
  generation keeps `r` for it. Windows' own session unlock is not a confirmation: it yields
  no signature.
- `getLastAuthenticationTime(authenticators)` answers the last such confirmation for the
  caller (elapsed realtime), else `BIOMETRIC_NO_AUTHENTICATION`.

### 4. The calls between the app's keystore and `auth`

Gesher extension transactions on the `auth` binder (`StandIn.Extension`), authenticated
by the calling uid: `ROOT` (rootId and `R`; may create the root, section 1), `REGISTER`
(per-use handle), `REDEEM` (per-use `KEK`, once), `RELEASE` (timeout `KEK`). They carry no
key material other than one `KEK`, over the same binder that already carries the app's
prompts. `AuthService.authenticate` and `FingerprintService.authenticate` stop refusing
`operationId != 0` and route it to section 6.

`ROOT` with create answers `DECLINED` while the user's decline of the setup holds (section
1). The app's keystore maps it to Android's answer on a phone without a secure lock screen,
today's refusal (`AndroidKeyStoreSecretKeys.checkUserAuthentication`): an
`IllegalStateException` with "Secure lock screen must be enabled to create keys requiring
user authentication" when the device credential is allowed, or "At least one biometric must
be enrolled to create keys requiring user authentication for every use" when only a strong
biometric is, wrapped in an `InvalidAlgorithmParameterException` by `KeyGenerator.init` and
`KeyPairGenerator.initialize` and in a `KeyStoreException` by `KeyStore.setEntry`. Apps answer
it by sending the user to the screen-lock or biometric setup, which offers the setup again.

### 5. What is reported

- **One fingerprint sensor, two strengths by state.** The maintainer decided to report the
  reader as `BIOMETRIC_STRONG` in the state below, accepting that Windows Hello's dialog
  also offers the PIN and does not say which was used (maintainer decision 1). The WinBio
  reader (ADR 0100) is reported `BIOMETRIC_STRONG` only when all hold: the desktop runtime (not protected);
  Windows 22000+ (ADR 0091); `KeyCredentialManager.IsSupportedAsync`; Windows Hello
  available for the user (`DeviceCredential`); the root usable or creatable (not refused
  on this Windows build for a signature that is not PKCS#1 v1.5, section 1, and its setup
  not declined by the user, section 1, maintainer decision 5); and the reader has at least
  one finger enrolled for this user.
  Otherwise it stays `BIOMETRIC_WEAK` exactly as ADR 0100, and without a reader nothing is
  biometric. No STRONG claim without a Windows Hello key that releases keys: an
  unconfigured, disabled or busy-for-10-minutes Windows Hello (ADR 0091 decision 7) drops
  STRONG.
- `getAuthenticatorIds()` answers `[id]` while STRONG: `id` is a 64-bit hash of the user's
  SID and the reader's enrolled set (units and sub-factors from `WinBioEnumEnrollments`).
  A finger added or removed changes it, which invalidates `STRONG`-only keys with
  `setInvalidatedByBiometricEnrollment(true)`. Removing a finger and enrolling the same
  finger index again between two reads is not seen (documented limit).
- `canAuthenticate(BIOMETRIC_STRONG)`: `SUCCESS` in the state above; `NONE_ENROLLED` with a
  reader and Windows Hello but no finger, and also while the user's decline of the root's
  setup holds (with a reader, an enrolled finger and Windows Hello), so that apps send the
  user to the biometric enrollment, which offers the setup again (step 5 must report it so);
  `NO_HARDWARE` otherwise. `DEVICE_CREDENTIAL` and
  `KeyguardManager.isDeviceSecure()` stay ADR 0091's single `DeviceCredential` answer.
- Generation with authentication: `STRONG | DEVICE_CREDENTIAL` or `DEVICE_CREDENTIAL` is
  accepted when `isDeviceSecure()` and KeyCredentialManager is supported; `STRONG` alone when
  STRONG is reported; otherwise today's refusals and messages, unchanged.
- `KeyInfo` of an auth-bound key: `isUserAuthenticationRequired() == true`, the type,
  validity, on-body and invalidated-by-enrollment values as stored,
  `isUserAuthenticationRequirementEnforcedBySecureHardware() == false` (the release is
  gated by the Windows Hello key, which is in the TPM when there is one, but the per-use
  and timeout rules and the operation itself run in software), `SECURITY_LEVEL_SOFTWARE`,
  `isInsideSecureHardware() == false`, as all Gesher keys.
- `setUserAuthenticationValidWhileOnBody(true)` with a timeout is accepted and has no effect
  (no on-body sensor, as on such a phone). `setUnlockedDeviceRequired`,
  `setUserConfirmationRequired`, `setUserPresenceRequired`, StrongBox and attestation stay
  refused.

### 6. The prompt: Windows Hello's own, once

- A request that needs a key binding (an `operationId` of an auth-bound key) or `STRONG`
  is confirmed by `RequestSignAsync(c)` on the root: Windows Hello's own dialog, where the
  user touches the reader or types the PIN. Gesher's WinBio dialog is not shown first: one
  prompt. Its success both verifies the user and unwraps `r`.
- A `CryptoObject` of a key without authentication, and a `STRONG` request without one,
  use the same dialog (there is nothing to release; the confirmation is still Windows Hello's).
  While no root exists yet, those two are confirmed by `UserConsentVerifier` instead, so
  that they never trigger the root's creation.
- A `BIOMETRIC_WEAK`-only request without a `CryptoObject` keeps ADR 0100's WinBio dialog
  (a finger match), and a `DEVICE_CREDENTIAL` confirmation keeps ADR 0091's
  `UserConsentVerifier` (it shows the app's text), except for an app that holds timeout keys
  of that type: its confirmation is the root signature, so that the window opens.
- Owner window: `RequestSignForWindowAsync`/`RequestCreateForWindowAsync` with the app's
  foreground window (ADR 0091 decision 11's rule) where Windows has them; otherwise the
  plain calls, then the dialog is brought in front of the app (Chromium's method), and
  owner-leaves-foreground cancels as ADR 0091 decision 12 (cancel through `IAsyncInfo`).
- Results: success → `onAuthenticationSucceeded` with
  `AUTHENTICATION_RESULT_TYPE_BIOMETRIC` when the request did not allow `DEVICE_CREDENTIAL`,
  and `..._DEVICE_CREDENTIAL` when it did. Windows does not say whether the finger or the
  PIN was used; the maintainer accepted `..._BIOMETRIC` for requests that do not allow the
  credential although the PIN may have been used (maintainer decision 1).
  `FingerprintManager` reports `isStrongBiometric` true.
  `UserCanceled` → `BIOMETRIC_ERROR_USER_CANCELED`; `NotFound` or a changed root →
  the request ends `BIOMETRIC_ERROR_HW_UNAVAILABLE` and the key reports
  `KeyPermanentlyInvalidatedException` at its next `init`; `SecurityDeviceLocked` →
  `BIOMETRIC_ERROR_LOCKOUT`; `UserPrefersPassword`, `UnknownError`, an HRESULT →
  `BIOMETRIC_ERROR_HW_UNAVAILABLE`. One terminal callback per request, as today.
- Nothing is prompted when an app starts, reads its store or lists aliases: `OpenAsync`
  and `RetrievePublicKey` show no UI.

### 7. Where it does not run

- **Protected runtime**: the private system server has no Windows Hello container; no
  STRONG, no auth-bound keys (today's refusals), as ADR 0091 has it for credentials. The
  maintainer decided that the protected runtime gets this in a later phase, not in this
  track: the desktop-user host (the one serving location and NFC, `desktop_media_host.cc`)
  will sign the root challenge for it (maintainer decision 3).
- **Remote Desktop**: Windows Hello is normally unavailable in a remote session; the keys
  stay, and requests end `HW_UNAVAILABLE` (timeout keys: `UserNotAuthenticatedException`)
  until the user is back at the console. To be measured.
- **Windows Hello disabled by policy, not set up, or Windows below 22000**: no STRONG and
  no new auth-bound keys; existing ones stay unusable but intact until Windows Hello
  returns (they are lost only if its container is deleted).

## User-visible changes

1. An app that creates a key requiring authentication no longer gets
   "Secure lock screen must be enabled" when Windows Hello is set up.
2. The first such key on a Windows account shows Windows Hello's prompt to set up Gesher's
   Windows Hello key, over the app's window: one prompt, or two in a row if Windows does not
   reuse the creation's confirmation for the first signature (to be measured). Again after
   a Windows Hello reset. If the user cancels it, it is not shown again by itself: apps'
   keys that require authentication fail as without a screen lock until an app sends the
   user to its screen-lock or biometric setup (Windows' sign-in options open), after which
   the next such key shows it again.
3. Fingerprint login in an app that uses a `CryptoObject` shows Windows Hello's own dialog
   ("Making sure it's you"), not Gesher's fingerprint dialog and not the app's text, once
   per use; the user can touch the reader or choose the PIN.
4. `canAuthenticate(BIOMETRIC_STRONG)` succeeds on a PC with an enrolled reader and Windows
   Hello; apps that hid fingerprint login now offer it.
5. After a Windows Hello reset, a PIN reset ("I forgot my PIN"), an administrator's reset of
   a local Windows account's password (from the next sign-in after the one where it was
   first seen, section 1), clearing the TPM, or adding or removing a finger (for keys invalidated
   by enrollment), those apps report their key invalid and ask the user to log in again.
6. Apps that confirm the device credential and then use a timeout key see Windows Hello's
   dialog without their own text.
7. Nothing changes in the protected runtime, for keys without authentication, or for apps
   that use only `BIOMETRIC_WEAK` or the device credential without keys.

## Validation plan

- **Measured so far**: `tests/biometrics/hello_key_probe.cc` builds with llvm-mingw
  (`-static`). Under Wine 9 the WinRT classes activate; `IsSupportedAsync` answers false and
  `OpenAsync`, `RequestCreateAsync`, `DeleteAsync` return `E_NOTIMPL`: Wine can run the
  unsupported path only.
- **Measured on a real Windows Hello machine** (Windows build 10.0.26300, the probe run by
  hand, 2026-12-22): `create` succeeded after one Windows Hello prompt (about 3.2 s);
  `open` in a new process took 31 ms with no prompt and returned the same public key
  (294-byte SPKI); two `RequestSignAsync` calls over one challenge each showed a prompt
  (about 3.5 s and 3.1 s: no cached confirmation) and returned 256-byte RSA signatures
  that were byte-identical and verify as PKCS#1 v1.5 SHA-256, not as PSS; `delete`
  succeeded. So (a) holds: the gate passed on that machine, and decision 1 checks it on
  every other.
- **Still to measure on real machines**: which calls answer `NTE_BAD_KEY_STATE` after an
  administrator resets a local account's password (DPAPI's `CryptUnprotectData` on `GKR1`,
  `OpenAsync`, `RequestSignAsync`), and that a new sign-in then gets a new logon session
  (`AuthenticationId`) and a probe that seals and opens; what an Entra ID account's DPAPI
  and Windows Hello key answer after a reset (until then its root is never declared lost,
  section 1); what a local account signed in with a Microsoft account (counted as a local
  account, section 1) answers after its password is reset or changed online, and whether
  its DPAPI survives that, since its root can be declared lost on `NTE_BAD_KEY_STATE`; and
  whether a domain account's Windows Hello key can answer it lastingly while DPAPI opens
  the record (its root then stays `UNAVAILABLE` until a Windows Hello reset);
  whether a `sign` right after `create` in the same process prompts again (the probe ran
  them as separate processes); behavior over Remote Desktop; the same results on Windows 11
  builds 22621 and 26100 and on a PC without a TPM; the definitions of the two unnamed
  interfaces above, once published.
- **Host contract tests** (`tools/test_android_keystore.py`, `AndroidKeyStoreContractTest`):
  with an in-process double of the four `auth` transactions and a software root: handles
  for every primitive; per-use refusal before confirmation with Android's exception per
  primitive; one redemption per handle; a new handle after reuse; timeout keys inside and
  outside their window; tampered policy, package or ciphertext → invalid; root change and
  authenticator-id change → invalid at `init`; `KeyInfo`; GKS6 unchanged without auth keys,
  GKS7 with one, earlier versions still reading GKS6; DPAPI path unchanged.
- **Service contract tests** (`tools/test_auth_service_contracts.py`): the STRONG matrix
  (no reader, no finger, no Hello, disabled, busy past 10 minutes, protected runtime, old
  Windows: never STRONG), `operationId` routing on both APIs, a handle confirmed for one
  uid not redeemable by another, the timeout clock, result types, cancellation and
  process death; root creation with a first signature that does not verify as PKCS#1 v1.5
  (a PSS or garbage double): credential deleted, no `GKR1`, the stage logged, no STRONG,
  no second prompt on the same Windows build and one new attempt after a build change.
  Since step 3 these contracts cover the root (creation, the PKCS#1 v1.5 gate with PSS,
  garbage and other-key doubles, the per-build refusal, lost roots, records that cannot be
  read now against records that never can, `NTE_BAD_KEY_STATE` from DPAPI, `OpenAsync` and
  an unwrap under section 1's rule (local accounts only, domain, Entra ID and unknown
  accounts never lost, the probe, two logon sessions read once per process, a process
  without a logon session from Windows never declaring a loss, logged once per process and
  record, a failure remembered for another record, a failure that cannot be remembered, each
  lost record copied aside under its own name before the setup's prompts and none shown when
  it cannot be or the file changed since, its own file left in place when the setup ends
  without a new root or its system server dies during it, a record another system server
  writes during the setup not overwritten, an answer about a record read again meanwhile, the
  old credential deleted only after the new root and kept when the new record is not
  written) against
  other HRESULTs, the creation's waiters and deaths, a
  setup the user declines (remembered across restarts, offered again by the screen-lock
  setup, cleared by a root made or found, checked again under the lock), the unwrap)
  and the four transactions (handles across uids, one redemption, process death, expiry,
  the timeout clock and its validities across restarts, tampered package, policy and `E`); the STRONG matrix, `operationId` routing, result
  types and prompt cancellation come with step 5.
- **Native** (step 2, done): the KeyCredential backend (`compat/devices/hello_key_win.cc`)
  against a controlled WinRT boundary (`tests/biometrics/hello_key_windows_test.cc`: fake
  activation factories, credentials and asynchronous operations; status and HRESULT
  mapping, cancellation, owner refusal, bringing the dialog to the front, reference
  counts) on both Windows CI runners (MSVC `/W4 /WX`, as the WinBio fixtures), and its
  unsupported path and the fakes under Wine. The Java backend over doubles of its natives
  (`tools/test_windows_hello_keys.py`).
- **Real machine only**: `tests/apps/keystore` extended with auth-bound keys and a
  `CryptoObject` prompt; reboot survival; Hello reset; finger enrollment change; a banking
  app's fingerprint login.

## Implementation plan (PR-sized)

1. This record and the probe; the probe's results on a real machine. Done.
2. Native KeyCredential backend and JNI (availability, open, create, sign with cancel and
   owner window), Java `WindowsHelloKeyBackend` with no production caller; native tests.
   Done: `compat/devices/hello_key_win.{h,cc}` and `hello_key_jni.cc`, with
   `WindowsHelloKeyBackend` and `WindowsHelloKeys` (null without the natives). Create and
   sign start only for a process that owns the foreground window (else `NOT_FOREGROUND`,
   no dialog), use the plain calls, and bring Windows Hello's dialog ("Credential Dialog
   Xaml Host") in front of that window for its first 3 s while the app is still in front;
   the window-owned calls wait for their published definitions. Cancel goes through
   `IAsyncInfo` with a 5 s grace, after which the operation is abandoned unread. Every
   `KeyCredentialStatus` is reported as itself; an unknown status, an empty key or
   signature and every failing HRESULT are `FAILED` with that HRESULT. The backend also
   offers the root's PKCS#1 v1.5 check (`verifiesAsPkcs1Sha256`).
3. The root (GKR1) in the system server and the four `auth` transactions, with contract
   tests; still no caller in apps. When the root's `create` (or its first `sign`) ends
   `CANCELED` or `FAILED`, the root calls `delete(name)` (no UI) for the credential it was
   creating, so that abandoned or half-created credentials do not pile up in the user's
   Windows Hello container; a cancel that Windows ignored may still create it late.
   Done: `HelloKeyRoot` keeps the credential `Gesher keystore <16 hex digits>` and its
   record in `data/system/keystore-root.sealed` (`GKR1`, then the record sealed with
   user-scoped DPAPI under its own entropy, `compat/credentials/account_crypto.c`), and a
   refused Windows build in `data/system/keystore-root-refused`. It exists only in the
   desktop runtime with the natives (none in the protected runtime). A create that ends in
   anything but success, `NOT_FOREGROUND` (nothing shown) or `ALREADY_EXISTS` (not this
   creation's), and a first signature that ends in anything but success, delete the
   credential; a first signature refused as `NOT_FOREGROUND` right after the create dialog
   closed is tried again up to 10 times, 100 ms apart (the creating process's death
   meanwhile ends it `CANCELED`). A created credential whose public key cannot be read is
   deleted and logged as `auth.hello-key.root-public-key-unreadable` (`UNAVAILABLE`), never
   remembered as a refusal of the build. A `ROOT` that may create blocks its binder call
   until the creation ends; concurrent ones wait for the same creation (at most 8; more are
   `UNAVAILABLE` at once), and the creating process's death cancels its dialog: that
   request is `CANCELED`, those that waited are `UNAVAILABLE` and may ask again. Before a
   creation shows anything, DPAPI must seal and open a probe (else `UNAVAILABLE` without a
   prompt). When a lost root's credential is still there under its name, it is deleted
   only after the new root is created; the credential of a record that can never be read
   cannot be named, so it stays in the user's Windows Hello container (a known leftover,
   one per such loss). A root that cannot be checked now is
   `UNAVAILABLE`, read again at the next call and never replaced: `OpenAsync` failing, the
   record's file not read (an I/O error, a sharing violation), or DPAPI unavailable (no
   natives) or failing with anything but an integrity error. A record that can never be
   read (not `GKR1`, an unknown version or format, or a seal DPAPI rejects as damaged:
   `ERROR_INVALID_DATA`, `NTE_BAD_DATA`, `CRYPT_E_BAD_MSG`, its Win32 error passed up from
   `account_crypto.c`), like a credential not found, a changed public key or an unwrap that
   fails the AES-GCM tag, is a lost root. `NTE_BAD_KEY_STATE` from DPAPI on the record, from
   `OpenAsync` or from an unwrap's `RequestSignAsync` is logged as
   `auth.hello-key.root-bad-key-state` with where it failed (once per process and record),
   and is a lost root only under section 1's rule (maintainer decision 4): a local account
   only (domain, Entra ID and unknown accounts stay `UNAVAILABLE`, logged as
   `auth.hello-key.root-bad-key-state-not-local`), the probe and two logon sessions
   (`keystore-root-bad-key-state`), the account's kind and logon session read once per
   process outside the root's lock (`HelloKeyRoot.Dpapi` as its `Account`:
   `nativeAccountKind` and `nativeLogonSession` in `account_crypto.c`, no network call);
   the lost record is then kept as `keystore-root.sealed.unreadable-<hash>` before the new
   setup's prompts, never overwriting one kept before (no prompt when it cannot be kept).
   Any other failing HRESULT stays `UNAVAILABLE`. A create or first signature the user
   cancels (`UserCanceled`) is remembered in `data/system/keystore-root-declined`: until an
   app opens the screen-lock setup (`AuthService.lockScreenSetupOpened`, from
   `ActivityTaskManagerService` through `sLockScreenSetupOpened` when
   `ms-settings:signinoptions` opened) or a root is made or found usable, `ROOT` with create
   answers `DECLINED` without a prompt (section 1, maintainer decision 5); a decline that
   cannot be written is logged and the next generation shows the setup.
   `UserAuthReleases` serves `ROOT` (with a create flag: only a
   generation creates), `REGISTER`, `REDEEM` and `RELEASE` on `auth` through
   `StandIn.Extension` (`UserAuthKeys` holds the codes, statuses, the policy's encoding,
   the HKDF info and the derivation the app's provider will share); a uid keeps at most 16
   waiting per-use operations, and `REDEEM` itself refuses a confirmation 5 minutes old.
   An ephemeral `E` must be a point of P-256 (else `BAD_REQUEST`); an unexpected failure
   serving a well-formed request is logged and answered `UNAVAILABLE`. The longest validity seen at `RELEASE` per package and type
   is kept in `data/system/keystore-auth-validity` (written atomically when it grows,
   never replaced while it cannot be read, and forgotten when the package is removed or
   its data is cleared, through the package manager's removal cleanup). `confirmed(...)` and `lastConfirmation(...)` are the entry
   points step 5's prompt calls after `HelloKeyRoot.unwrap`; until then no key is ever
   released, and no authenticator id is current. Contracts:
   `tools/test_auth_service_contracts.py` (`tests/biometrics/UserAuthKeyContracts.java.in`)
   over a software Windows Hello key double; the screen-lock setup's hook in
   `tests/dex-services/gesher/services/SettingsIntentsTest.java`.
4. App provider: `KeyStoreCryptoOperation` on every SPI, per-use and timeout state
   machines (a timeout key's generation ends with one `RELEASE`, section 3),
   `GKU1`/`GKS7`, `KeyInfo`, generation accepted when available; host tests.
5. `AuthService`/`FingerprintService`: `operationId` routing, the Hello dialog, STRONG by
   state, `getAuthenticatorIds`, `getLastAuthenticationTime`; contract tests; amend
   ADR 0091 decisions 5 and 10, ADR 0100 "Never a key", docs/keystore.md,
   docs/system-features.md.
6. Fixture app and real-machine validation.
7. Later phase, not in this track (maintainer decision 3): the protected runtime's
   desktop-host signer.

Estimate: steps 3 to 6 about three weeks of work; step 7 about one more.

## Rejected alternatives

- **Wrap the whole store** (PR #794): protects keys without authentication behind a
  prompt-less TPM unwrap and does not bind any release to a confirmation.
- **UserConsentVerifier, then release a DPAPI- or TPM-protected key**: the release would
  not depend on the verification (ADR 0091 "done halfway").
- **One prompt from Gesher's WinBio dialog, then Windows Hello**: two prompts, and the
  WinBio match itself releases nothing.
- **A key per Android key in Windows Hello**: a Windows Hello prompt at every generation
  (the credential's creation prompts) and credentials left behind by uninstalled apps.

## Maintainer decisions (2026-12-22)

The three questions this record asked were answered as its recommendations:

1. **What `STRONG` means here.** Report the reader as `BIOMETRIC_STRONG` in the state of
   section 5, and `AUTHENTICATION_RESULT_TYPE_BIOMETRIC` for requests that do not allow the
   device credential, accepting that Windows Hello's dialog always offers the PIN and does
   not say whether the finger or the PIN was used. Most banking apps check
   `BIOMETRIC_STRONG` before they offer fingerprint login.
2. **The one-time setup prompt.** Creating Gesher's Windows Hello key and its first
   signature prompt once, or twice in a row if Windows does not reuse the creation's
   confirmation for that signature (to be measured), and the setup appears automatically
   at the first auth-bound key generation of a Windows account (again after a Windows
   Hello reset). There is no Gesher setting to create it ahead of time. A setup the user
   cancels is not shown again by itself (decision 5).
3. **Protected runtime.** Not in this first track. A later phase lets the desktop-user
   host sign the root challenge for the protected runtime (implementation step 7).

After step 3 the maintainer decided:

4. **An administrator's password reset.** When an administrator resets the Windows user's
   password, the user's DPAPI and Windows Hello keys answer `NTE_BAD_KEY_STATE`. Step 3
   treated that as a root that cannot be checked now, which is never replaced, so the user's
   auth-bound keys stayed unavailable for good and no new ones could be made. It is a lost
   root (section 1): its keys become permanently invalid, as Android reports
   `KeyPermanentlyInvalidatedException`, and the app can make new ones under a new root.
   Because apps delete their data with such keys, it is lost only on a local account and
   only when it lasts (section 1's rule: DPAPI seals and opens now, the record failed in two
   logon sessions), and the lost record is kept aside. A domain account, whose DPAPI an
   administrator's reset does not lose (the domain's backup key), and an Entra ID account,
   not measured yet, are never declared lost on it: their root stays unavailable, with the
   reason logged.
5. **A setup the user cancels.** Step 3 showed the setup again at every auth-bound key
   generation while no root existed, also right after the user canceled it. A cancel is
   remembered, and the setup is not shown again by itself: the app's generation fails as on
   a phone without a secure lock screen. Android's apps answer that by sending the user to
   the screen-lock setup; when an app opens it here (Windows' sign-in options, also for
   `DevicePolicyManager.ACTION_SET_NEW_PASSWORD`), the next generation shows the setup again
   (section 1).
