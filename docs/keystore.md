# AndroidKeyStore persistence

Gesher's AndroidKeyStore provider keeps software AES, HMAC, RSA and EC keys.
New stores use a `GKS3` envelope containing Windows user-scoped DPAPI ciphertext
of the existing `GKS2` records. Serialization and protection finish before a
temporary file is created, then the ciphertext is flushed and atomically
replaces the previous store. There is no plaintext write fallback. Authentication,
library-loading and persistence failures propagate to the application.

Valid existing `GKS2` stores are sealed on the first load under the same lock
as mutations, including when the application only reads keys. Existing `GKS1`
and unknown-authentication legacy keys still require the host archival protocol;
their aliases and certificates survive but their old private key bytes are not
released. The archive service leaves `GKS3` ciphertext untouched; the provider
authenticates it and validates the enclosed authorization metadata before use.

DPAPI binds persisted keys to the runtime's Windows identity. The protected
service runtime uses its separate identity and restrictive data-directory ACLs.
The ordinary per-user runtime uses the desktop user's identity. Code running as
that same identity can invoke DPAPI, and the provider's software keys remain
exportable in the application process. This does **not** provide TPM/StrongBox,
hardware attestation, non-exportable broker keys, or protection from malware
running as the ordinary runtime's Windows user. User-authenticated key generation
and import remain unsupported. These limitations leave issue #783 open.

The framework CI workflow runs the actual production provider with the production
DPAPI JNI entry point under a host JVM on Windows 2022 and Windows 2025, covering
first-load migration, restart, ciphertext tampering, failed publication and
concurrent processes. Linux exercises the same Java persistence code with an
explicitly isolated AES-GCM fixture and provides no Windows protection evidence.
Neither host JVM execution nor the standalone AppContainer DPAPI primitive probe
qualifies a complete service-identity Android application/ART launch; that remains
a separate end-to-end requirement.
