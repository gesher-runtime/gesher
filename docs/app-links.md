# Verified Android App Links

Android 12 and later open an `http`/`https` link in an app only when that app is
approved for the link's host: the host verified the app through Digital Asset
Links, or the user selected the app for the host. Otherwise the link opens in a
browser. Gesher implements the same contract; the Windows default browser
(`com.gesher.browser`, docs/network.md) is one of the browsers.

## What applications observe

- **Resolution.** For a domain verification intent (an implicit `ACTION_VIEW`
  of an `http`/`https` URI with a valid host, resolved as a default action, as
  `startActivity` and `resolveActivity(..., MATCH_DEFAULT_ONLY)` do), only the
  packages with the highest approval for the host remain: verified before
  selected. With no approved package the browsers remain, every installed
  browser APK and the Windows default browser, in that order. Queries without
  `MATCH_DEFAULT_ONLY`, intents with another category, package-restricted and
  explicit intents are unchanged (AOSP's `isDomainVerificationIntent` and
  `filterCandidatesWithDomainPreferredActivitiesLPrBody`). Gesher has no
  default-browser role, so every browser is kept.
- **Collection.** Web domains are the hosts of activity filters with `VIEW`,
  `BROWSABLE`, `DEFAULT` and an `http`/`https` scheme. For apps targeting
  Android 12+, only `android:autoVerify="true"` filters whose schemes are all
  `http`/`https` are verified, each domain on its own; for older targets,
  `autoVerify` on any such filter verifies every `http`/`https`-only web
  filter's domains (AOSP's `DomainVerificationCollector`).
- **`DomainVerificationManager`.** `getDomainVerificationUserState` answers the
  calling package for itself, and other callers with
  `UPDATE_DOMAIN_VERIFICATION_USER_SELECTION`; it reports each web domain as
  `DOMAIN_STATE_VERIFIED`, `_SELECTED` or `_NONE` and the "open supported links"
  preference. `getDomainVerificationInfo`, `queryValidVerificationPackageNames`
  and `setDomainVerificationStatus` belong to the verifier
  (`DOMAIN_VERIFICATION_AGENT`, or the system); selections, the link-handling
  preference and `getOwnersForDomain` need
  `UPDATE_DOMAIN_VERIFICATION_USER_SELECTION`. These are signature/privileged
  permissions, so ordinary apps get `SecurityException`, as on Android. A
  domain another package has verified cannot be selected
  (`ERROR_UNABLE_TO_APPROVE`); selecting a domain removes another package's
  selection of it. The domain set ID changes whenever the package is updated.

## Verification

Gesher's system server is the verifier (`AppLinkVerifier`). For each domain it
requests `https://<domain>/.well-known/assetlinks.json` (a wildcard
`*.example.com` on its root), through the system server's network stack with
Windows' proxy settings and trusted roots. There is no cleartext request, no
redirect is followed, the body is limited to 1 MiB with `application/json`, a
connection or read waits at most 10 s and the request 30 s. The domain is
verified (`STATE_SUCCESS`) only when the statement list grants
`delegate_permission/common.handle_all_urls` to the package name and to every
certificate the package is currently signed with (SHA-256 fingerprints, from the
APK's verified signature). `include` statements are not followed.

Failures are recorded honestly in `DomainVerificationInfo`, with
verifier-defined states:

| State | Meaning | Retried |
| --- | --- | --- |
| 1024 | The statement list does not grant this package and signer. | At the next boot or update |
| 1025 | The host answered without a usable statement list (status, redirect, content type, size, syntax). | At the next boot or update |
| 1026 | The host could not be reached (name resolution, connection, TLS, timeout, HTTP 408/429/5xx). | After 1 min, 5 min, 30 min, 2 h and 6 h, then at the next boot or update |

Without a network connection, links of unverified domains open in the browser.

## Lifecycle

- State is bound to the exact installed package record. A newly installed,
  updated or booted package has no approval until its declared domains and
  verified signer are read again; then verification runs in the background.
- An update by the same signer keeps verified domains and the user's choices
  while the domains are re-verified; an unreachable host does not revoke a
  verification, a definitive answer does.
- A signer change discards the previous verification results, selections and
  link-handling preference, and verifies again with the new certificate.
- Uninstalling removes the package's state, durably.
- State is kept in the device's `data/system/domain-verification` (written
  atomically); unreadable state is ignored and grants nothing.

## Not implemented yet

- A Control Center screen for "Open by default" (`APP_OPEN_BY_DEFAULT_SETTINGS`
  opens the app's Control Center page): users cannot yet select domains or turn
  link handling off themselves; privileged callers can, through the API.
- Dynamic App Links (`setUriRelativeFilterGroups`, Android 15+ relative filters
  from `assetlinks.json`), `FLAG_ACTIVITY_REQUIRE_NON_BROWSER`/`_REQUIRE_DEFAULT`,
  a disambiguation dialog between several approved apps (the first is used, as
  for other Gesher resolutions), and `include` statements.

## Tests

`tools/test_app_links_contracts.py` runs the production verifier against a
local HTTPS server whose throwaway certificate only the test trusts, and the
domain state through restarts, updates, signer changes, retries, corrupt state
and uninstall. `AppLinksContractTest` (Windows framework track) runs production
`PackageManagerService` resolution, the collector and the `domain_verification`
Binder service with Android's `IntentFilter`, `ResolveInfo` and
`DomainVerificationManager`; its statement-list verdicts are a fixture.
