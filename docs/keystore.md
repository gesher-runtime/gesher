# AndroidKeyStore

Gesher installs an `AndroidKeyStore` JCA provider in each app process
(`app/java/com/gesher/app/AndroidKeyStore.java`). Android's provider talks to the
keystore2 service and KeyMint; Gesher has neither, so the keys are software keys
kept in the app's data directory (`.gesher-keystore`). They have no hardware,
encryption or user-authentication binding. The provider is not an OS isolation
boundary between processes of the same Windows user.

## What apps get

- KeyGenerator `AES` and `HmacSHA1`/`224`/`256`/`384`/`512`, KeyPairGenerator `RSA`
  and `EC` (with a self-signed certificate), KeyFactory `RSA`, `EC`, and
  SecretKeyFactory `AES`/`Hmac*` for `KeyInfo`, initialized with a
  `KeyGenParameterSpec` (or the deprecated `KeyPairGeneratorSpec`).
- Imports through `KeyStore.setEntry` with `KeyProtection`. RSA and EC private keys
  can also be stored with `setKeyEntry` without one.
- Keys are opaque handles: `getEncoded()` and `getFormat()` return null and private
  keys expose no key material (`RSAKey`/`ECKey` only, as Android's).
- Every `Cipher`, `Mac`, `Signature` and `KeyAgreement` initialization checks the
  key's stored authorization: purpose, digest, block mode, encryption and signature
  padding, the OAEP digest, randomized encryption (no caller IV), and validity
  (`KeyNotYetValidException` before the start, `KeyExpiredException` after the
  origination end for encryption and signing, after the consumption end for
  decryption and verification). Denials are `InvalidKeyException`s, as on Android.
  Public-key operations are ordinary software operations.
- `KeyInfo` reports the stored authorization, `SECURITY_LEVEL_SOFTWARE` and
  `isInsideSecureHardware() == false`.

Refused, because Gesher cannot enforce them: user authentication, user presence or
confirmation, unlocked-device binding, usage counts, rollback resistance, key
attestation and StrongBox (`StrongBoxUnavailableException` from `generateKey` /
`generateKeyPair`).

A `KeyPairGeneratorSpec`, and a private key stored without `KeyProtection`, get
Android's legacy authorization: every purpose, digest and padding the algorithm
supports, without randomized encryption.

## Keys from earlier Gesher versions

Stores written before authorizations existed (format GKS1) are rewritten once in
the current format when first read, under the store lock:

- **Symmetric keys stay as they were.** They have no authorization, are not
  restricted, and `KeyStore.getKey` returns them as raw `SecretKeySpec` keys whose
  `getEncoded()` returns the key bytes. This keeps ciphertext they protect
  readable; it differs from Android, where every keystore key is restricted and
  non-exportable. Whether to change it is a maintainer decision.
- RSA and EC keys get Android's legacy authorization (above) and become opaque
  handles, with an identity derived from the alias and creation time so a handle
  stays valid across the rewrite.

## The store

- One file per app, shared by its processes. Writers hold a lock file
  (`.gesher-keystore.lock`), reload the file, and publish a new version by writing
  a temporary file and renaming it over the store. A temporary file present while
  the lock is held was left by a writer that died before publishing; the next
  writer removes it.
- Readers compare the file's modification time and size with the version they read
  and do not open an unchanged file.
- A file that cannot be parsed is renamed to `.gesher-keystore.unreadable-<time>-<id>`
  (its bytes are kept) and the app continues with an empty store. KeyStore reads
  never throw for an unreadable or temporarily inaccessible store; an I/O failure
  keeps the last version the process read.
- Raw key bytes are cleared from the provider's own buffers after use.

## Validation

`tools/test_android_keystore.py` (framework CI job) runs the provider classes on a
JVM with the platform JCA providers: generation, imports, allowed and denied
operations, validity, StrongBox refusal, the GKS1 rewrite, unchanged-file reads,
quarantine of an unreadable file, abandoned temporary files, and two writer
processes sharing one store. `tests/apps/keystore` is a signed fixture app using the
same API; the package job runs it on the installed Gesher runtime
(`run-windows.ps1`). No CI job runs it on Android.
