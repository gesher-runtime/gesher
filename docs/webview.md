# WebView on WebView2 (roadmap phase 5)

## Download navigation cancellation

WebView2's download handoff can finish the main-frame navigation with
`ConnectionAborted` while the actual download proceeds through Android's
`DownloadListener`. This must not cause an app to replace its page with an
offline screen. Android WebView excludes Chromium `ERR_ABORTED` from
`onReceivedError` ([AwContents](https://chromium.googlesource.com/chromium/src/+/f08cb003ea22c8c126279a8de1ac604e4dd13b0f/android_webview/java/src/org/chromium/android_webview/AwContents.java)).
WebView2's [DownloadStarting](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2_4)
event supplies the download URI but no navigation ID, and its
[error status](https://learn.microsoft.com/en-us/dotnet/api/microsoft.web.webview2.core.corewebview2weberrorstatus)
alone does not establish a download.

Gesher enables the CDP Network and Page observers before releasing queued API
loads, initializes the root frame identity and retains only root HTTP(S)
Document request metadata. A request ID owns its loader, frame, final URL,
method and response status. Redirects update that same request ID; an iframe's
identical URL and a later navigation's identical URL cannot cancel another
request's real error. `loadingFailed` distinguishes Chromium `ERR_ABORTED`
from a genuine `ERR_CONNECTION_ABORTED`. Canceled requests report no network
error. HTTP errors (including authentication consent/retries) stay with the
existing COM path. Successful downloads remain the app's operation through its
DownloadListener; the observer never reports a download as completed.

COM retains every existing page-start/page-finish, veto and API-load ownership
rule. CDP reports only the exact noncanceled network errors. Failed captured
COM finishes make a read-only `Page.getFrameTree` round trip before delivery;
the original captured API number is preserved. An outstanding finish is bounded
to one second plus the existing one-second sweep, and at most 64 are retained.
Actual WebView2 158 probes observed canceled download and explicit stop events
before COM completion; a truncated HTTP 200 body failed after COM completion
but before the round-trip callback. This improves error-before-finish delivery
without assuming a mapping between COM navigation IDs and CDP request IDs.
The probes do not establish a formal ordering guarantee across all runtimes.

Only 256 outstanding root document identities are retained. Local identity
pressure reports `ERROR_TOO_MANY_REQUESTS` for the incoming request and stops
the view; the view remains reusable and pending cancellations follow normal
COM lifecycle delivery. Full browser-accepted URLs are kept without truncation.
Setup failure or a five-second setup timeout keeps the existing COM error path;
a malformed/unavailable observer restores that path and logs a diagnostic.
Process loss and destruction clear the observer. No CDP JSON, headers or bodies
are logged or retained by Gesher. Response-body buffers are explicitly zero;
the POST serialization limit is one byte because zero means unlimited in
[Chromium's inspector](https://raw.githubusercontent.com/chromium/chromium/main/third_party/blink/renderer/core/inspector/inspector_network_agent.cc).
The [CDP schema](https://raw.githubusercontent.com/ChromeDevTools/devtools-protocol/master/pdl/domains/Network.pdl)
defines the request/loader/frame identities and cancellation/error fields.

`tools/test_webview_download_navigation.py` exercises production JSON identity
handling and resource/lifecycle limits. The Windows `FeaturesActivity` fixture
exercises attachments, unsupported MIME, redirects, Basic authentication,
repeated same-URL main/frame downloads and adjacent real failures through
WebView2. Host tests alone do not establish COM event order or app behavior.

## HTTP authentication while retaining the live source

WebView2's [Basic authentication sequence](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/basic-authentication#navigations-for-basic-authentication)
commits a blank document before requesting credentials. A subsequent successful
download therefore leaves that blank document visible. Gesher handles the
challenge earlier through a private packaged extension using
[`webRequest.onAuthRequired`](https://developer.chrome.com/docs/extensions/reference/api/webRequest#event-onAuthRequired).
The app still receives `WebViewClient.onReceivedHttpAuthRequest` on its WebView's
Looper and chooses whether to proceed or cancel. The browser resumes the original
request, including its method, upload body, redirects and credential retries.
Gesher neither reconstructs the source DOM nor reloads its history entry.
As on Android, the app sees one callback per challenge. A request that is
blocked on a challenge cannot be challenged again until it is answered, so the
worker joins a second `onAuthRequired` for the same request to the pending
prompt and answers every delivery with the app's choice. (WebView2 131
sometimes delivers a challenge twice; the browser-side cause is not known.) A
retry after rejected credentials is a new challenge and prompts again.

The extension receives authentication and request identity metadata only. Its
`onBeforeRequest` listener requests no body access. CDP Fetch interception is
deliberately unused: its request-stage implementation collects full form and
blob upload bodies independently of Network's POST serialization limit. Actual
isolated probes confirmed that overhead; the metadata-only extension preserves
the original browser request without those additional body copies.

`chrome.debugger.getTargets` maps the browser's real tab ID to the exact CDP
target ID of the owning WebView. URL equality is never an ownership check. The
native bridge installs the extension from the runtime's source-bound
`webview-auth-extension/manifest.json` and `worker.js`, rather than an
app-writable profile directory. The manifest public key gives it the stable ID
`njmgmkjdhpmipobhjndpkbpegchdmpge`; installation rebinds that ID to the trusted
runtime folder once per process. Only that worker's verified session and default
execution context receive a unique per-owner native binding. A readiness and
target-registration handshake precedes release of queued application loads.
The worker acknowledges readiness only after all four network metadata listeners
are installed. If its extension API bindings are not initialized yet, hello is
retried within the existing handshake deadline; a partially initialized worker
cannot release queued loads as though authentication were available.
Each newly authenticated worker session first enables Runtime context
notifications. If the existing 100 ms discovery turn still observes no context,
it resets that session's Runtime domain once: an already enabled domain does not
repeat its existing contexts, while an unnecessary disable can stall a fresh
Runtime 131 worker. Both steps share the original 10 s handshake deadline.
The reset is confined to that worker session; the packaged origin and
default-context checks still establish the binding, and page sessions retain
their own console subscriptions.

Owners sharing one browser profile have separate channels, epochs, bindings and
pending responses. Stop and Destroy invalidate view generations; each actual
request captures its generation before authentication so queued metadata and
late consent cannot reopen a canceled request. Before prompting, the worker
rechecks the live target/tab pair to reject recycled tab IDs. The Java broker
serializes coordination on one Looper and dispatches prompts to each target
WebView's own Looper. Restart retires old sessions and bindings; live-target
inspection prunes orphaned owners without canceling another live owner.

Cancellation supplies no credentials. The browser delivers the server's actual
401/407 response; the implementation does not synthesize one. Credential denial
and retries remain browser/server decisions. Pending identity and prompt maps
are bounded, and stale replies are ignored. If the runtime, policy or bridge
cannot provide early authentication, ordinary content remains usable and HTTP
authentication fails closed; it does not silently claim a successful download
or fall back to a second application consent prompt.

Host tests exercise the production worker and Java coordinator, including
identical URLs, multiple owners, asynchronous registration and stale replies.
The isolated native `webview_auth_context_test` uses the real packaged worker and
WebView2 to seed an already enabled domain, confirm that re-enabling loses the
context notification, and verify recovery through the scoped reset. It does not
replace the Windows/ART authentication and download checks.
The Windows/ART fixture additionally covers real credential retries, cancellation,
POST bodies, redirects, retained live DOM state, Stop and Destroy. Passing host
tests does not by itself establish installed WebView2 extension/session behavior.

Goal: `android.webkit.WebView` works in Gesher's apps, backed by Microsoft
Edge WebView2 (the Chromium runtime Windows 10/11 ship), with no WebView APK.
Work happens on branch `wip/webview`; the decision record is
[ADR 0041](decisions/0041-webview-webview2.md).

Current Web3 acceptance: full40466021634 at
160e25e8a77857cc50dd3e7c76e0616fb9fd1043 combines the prepared Web3 code
with Windows4 and verified process-exit freshness. Both actual Windows logs
have14 Web3 PASS, five single-process VM0, six launcher0 and six fresh
child0 records, and zero failed tests. All28 jobs, actual package23 and both
ten-app e2e sets pass; Root independently accepted the bounded source.
The formerly open backing-cache prerequisite is closed by the included
generation/PID-aware exit implementation and actual app0/23/0 controls.
[Frozen combined evidence](handoff/tracks/windows4-final.md) supersedes the
older diagnostic status notes below. Web4/ADR0072 contracts remain open;
this result does not establish arbitrary accessibility or screen-reader UX.

## How it fits

```
 app's View tree (hwui draws it into the app's Win32 window, gesher::Window)
   └─ android.webkit.WebView ── mProvider ──► GesherWebViewProvider (gesher-app.jar)
                                                │  WebView2Host (JNI, posts to ...)
                                                ▼
 the WebView thread (one per process, an STA with a message loop)
   Host (compat/webview/webview_host.cc) ── ICoreWebView2Controller
     container window "GesherWebView" = WS_CHILD of the app's Win32 window,
     at the view's visible rectangle; WebView2 draws into it (DirectComposition)
```

- **The provider.** `com.gesher.app.webview.GesherWebView.install()` (called
  from `Main.bootstrap`, so in gesher-app's single process, the system server
  and every app process) sets `WebViewFactory.sProviderInstance` to
  `GesherWebViewFactory`. `WebViewFactory.getProvider()` returns it before it
  would look for a WebView package, so `new WebView(context)`,
  `CookieManager.getInstance()`, `WebStorage.getInstance()`,
  `WebSettings.getDefaultUserAgent()` and `WebView.setWebContentsDebuggingEnabled`
  work with no WebView APK.
- **The provider package.** The system server's `webviewupdate` service
  (`com.gesher.server.WebViewUpdateService`) names the built-in provider, and
  the device declares `android.software.webview` while the WebView2 Runtime is
  installed (docs/system-features.md). So
  `WebView.getCurrentWebViewPackage()` (which asks that service while no
  provider APK is loaded in the process) returns a `PackageInfo` for
  `com.gesher.webview` whose `versionName` is the installed WebView2 Runtime's
  Chromium version (`158.0.4370.33`; `versionCode` build * 100000 + patch *
  100, as Chrome numbers them). Apps that check the WebView's major version
  before loading one (Capacitor's `Bridge.isMinimumWebViewInstalled`) work.
  Without a runtime it is null, as on a device with no WebView package. The
  provider is not an installed APK: `PackageManager` does not list
  `com.gesher.webview`.
- **One WebView = one WebView2 controller** (`GesherWebViewProvider`, which is
  the WebViewProvider, its ViewDelegate and ScrollDelegate). It is created
  with the WebView, parked in a hidden window of the WebView thread until the
  view is attached; `loadUrl` and friends work before that.
- **Placement.** On attach the provider registers pre-draw, scroll-changed and
  global-layout listeners. Each time the view's place may have changed it
  computes the HWND of the window it is in (`WindowSession.hwndOf(view.getWindowToken())`:
  the session keys its windows by the IWindow binder, which is the view's
  window token), `getLocationInWindow` and `getGlobalVisibleRect`, and when
  anything differs sends them to the host: the container window gets the
  visible rectangle (so a WebView scrolled partly out of a ScrollView is cut
  off) and the controller's bounds are the whole view relative to it. A view
  that is not shown, in an invisible window or fully clipped hides the
  container. Detaching parks the container (waiting up to 1 s, before the
  window can go). Window coordinates are the Win32 client area's (one device
  pixel each, as hwui draws them). The app window gets `WS_CLIPCHILDREN`, so
  gesher::Window's `WM_PAINT` of hwui's frame does not cover WebView2.
  Moves of the top-level window reach WebView2
  (`NotifyParentWindowPositionChanged`) through a `SetWinEventHook`
  (`EVENT_OBJECT_LOCATIONCHANGE`, out of context) on the WebView thread, so
  `<select>` popups and the like open in the right place. No code of the
  window track changes: the container is a child window of another thread
  (Windows attaches the two threads' input).
- **Views over the WebView.** The container is a child window, so it covers
  whatever the app draws over the WebView in its own surface (Notes' floating
  edit button stayed hidden under a blank WebView2, e2e run 40135241966).
  Each placement also collects the views drawn above the WebView's branch:
  in every ancestor, the siblings after it (or with a higher Z), descended to
  views with a background or without children, visible and overlapping the
  visible rectangle. A passive transparent view is not cut out: exactly a
  `View`, `FrameLayout` or `Space` (no subclass) whose background is none or
  exactly a `ColorDrawable` (no subclass or other drawable, even one that
  reports itself transparent) that is untinted, of alpha 0 and with no color
  filter, with no background tint, foreground, listener (`mListenerInfo`),
  overlay (`mOverlay`), touch delegate, animation, scroll bars, nonzero Z,
  tooltip text (a tooltip makes the view consume touches) or pointer icon,
  and not clickable, long- or context-clickable, focusable or focused (if
  those two framework fields cannot be read, no view is passive). It draws
  nothing and takes no input, so the WebView's pixels stay visible there and
  its mouse, touch and pen input goes to WebView2, as Android passes such a
  view's touches on to the views below it (so an empty full-window
  placeholder does not blank or block the page). This holds only when every
  container between the view and the WebView's ancestor is itself passive
  (none for that ancestor's own children): inside any other container, such
  as a custom `ViewGroup` or a `ConstraintLayout` with no background, a
  passive view is cut out, as that container can still take the touch
  (`onInterceptTouchEvent`, `onTouchEvent`) or draw over the area. A passive
  `FrameLayout` is descended into, so its drawn children are still cut out;
  past the depth limit (16) it is cut out whole. The other views' shapes are
  cut out of the container's window region (`SetWindowRgn`), so the app's
  pixels show and the app's window gets the mouse there: each view's outline
  (`ViewOutlineProvider`: a round button is an oval, a card a round rect, a
  path a polygon from `Path.approximate`), else its visible rectangle. The
  WebView's own outline, and its ancestors', when they `clipToOutline` is
  kept as the region's base (rounded corners).
  Scale and rotation of those views are not applied. The log says
  `gesher-webview: N view(s) over the WebView cut out of its window: oval
  300,300-360,360; ...` when they change (ADR 0050). When a cut-out view
  covers the WebView's whole visible rectangle, the line ends with
  `| full-cover candidate: ` and the first such view's class name,
  background and foreground drawable classes (with the background's alpha
  for a `ColorDrawable`), alpha, Z, `willNotDraw`, clickable, focusable and
  child count, to find the view behind a WebView that is hidden entirely.
- **Input and focus.** Mouse, touch, pen and keys over the WebView go to
  WebView2's own window; the app's window and its InputChannel never see
  them. WebView2 getting focus (a click) makes the WebView the focused view
  (`requestFocus`); the WebView getting Android focus moves keyboard focus
  into WebView2 (`MoveFocus(PROGRAMMATIC)`); losing it gives the keyboard
  back to the app's window. Tab past either end of the page moves Android's
  focus to the next or previous view.
- **Density.** The controller ignores the monitor's scale
  (`ShouldDetectMonitorScaleChanges` off) and rasterizes at Android's density
  (`RasterizationScale` = density / 160), so a CSS pixel is a dp, as in
  Android's WebView.

Controllers are created one at a time: a second
`CreateCoreWebView2Controller` while one is pending fails with
`ERROR_INVALID_STATE` (0x8007139f), so creations queue on the WebView thread.
The queue also waits for the current host's authentication worker and network
observer setup to finish, or for its startup to fail or be cancelled. Extension
registration alone does not release this startup barrier. Existing setup
deadlines remain unchanged. Continuations leave the SDK callback and do not
advance from an STA message pumped inside a nested COM call. This applies to
all SDK event/completion handlers and the synchronous host-object bridge,
including CDP readiness callbacks.
The posted continuation only marks pending work. The outer owner message loop
starts the next controller after `DispatchMessage` returns, so a pump in the
SDK's own tail after `Invoke` returns cannot start it either. No delay or
controller retry substitutes for this dispatch boundary.

## Threads

WebView2 objects belong to the WebView thread. Every `Host` call posts a task
there (a message-only window) and returns; the order of calls is kept. Events
come back on the WebView thread; `GesherWebViewProvider` hands them to the
WebView's Looper (`Handler`), so WebViewClient and WebChromeClient run on the
app's UI thread as on Android. Exceptions, each bounded so a stuck side never
hangs the other for long:

- `shouldOverrideUrlLoading`: WebView2's `NavigationStarting` must be answered
  synchronously, so the WebView thread waits for the UI thread's answer (up
  to 5 s, then the navigation goes ahead). It is asked only when the client
  overrides either `shouldOverrideUrlLoading` and only for navigations the
  page or the user started (not `loadUrl`, `reload`, back/forward). The
  WebView's own loads are told apart even when several are issued before
  WebView2 starts the first (`ApiNavigations`; WebView2 starts each one, or
  only the last of identical ones). A load stops counting as the WebView's
  own once a main-frame navigation that started after WebView2 was handed it
  ends without being superseded (the native host numbers the loads it hands
  over), so a page navigation to the same URL later reaches the app. The
  cutoff is captured before calling the client: a load still queued on the
  WebView thread, including one issued inside that callback, cannot exempt
  the older page navigation or lose its supplied document to it. The number
  advances in the same queued operation that hands the load to WebView2. The
  URLs the WebView loads are compared with those WebView2 reports in the
  form WebView2 reports them (lower-case scheme and host, the default port
  dropped, an empty path `/`, spaces and non-ASCII characters
  percent-encoded), here and for `loadDataWithBaseURL`'s base URL.
- HTTP(S) `@JavascriptInterface` calls remain synchronous for JavaScript, but
  execute in order on a per-view JavaBridge worker. A deferred reserved request
  leaves WebView2's STA free to answer synchronous Android cookie APIs. Other
  schemes retain the legacy WebView-thread transport and its cookie limitation.
- Requests (`WebResourceRequested`) are deferred and answered from a worker
  pool (`shouldInterceptRequest` runs there, off the UI thread, as on
  Android). Supplied inline HTML is claimed on the WebView thread before
  dispatching the worker. The worker keeps that immutable body/MIME snapshot,
  so its delay cannot consume a newer navigation's response allowance.
- `CookieManager.getCookie` waits for WebView2 (up to 5 s); it returns null
  when called on the WebView thread itself.
- Detaching waits up to 1 s for the container to be parked.
- `capturePicture` and `findAll` wait up to 3 s; their results are taken on
  the WebView thread (not posted to the UI thread, which may be the waiting
  one).
- The Windows file dialog runs modally on the WebView thread (its modal loop
  keeps WebView2's events going).

## URLs

WebView2 cannot serve an APK's assets and does not let the host intercept
`file:` requests, so `file:///X` is loaded as
`https://gesher-file.example/X` (`FileUrls`, `kFileOrigin`), and every request
there is answered by Gesher: `file:///android_asset/...` from the APK's
assets, `file:///android_res/<type>/<name>` from its resources, other paths
from the disk when `WebSettings.getAllowFileAccess()` (Android's default for
current target SDKs is no). The app sees the `file:///` URLs everywhere
(`getUrl`, `onPageStarted/Finished`, `WebResourceRequest`, console sources).
Pages see the https origin: same-origin requests between assets work without
`setAllowFileAccessFromFileURLs`; `location.protocol` is `https:`.

Android exempts a file: page from CORS when the app calls
`setAllowUniversalAccessFromFileURLs(true)` (Cordova does with
`AndroidInsecureFileModeEnabled`): its requests carry `Origin: null` and are
never checked. On WebView2 the file origin is a real https origin, so Chromium
checks them, and a server that allows only `null` or nothing at all fails them
(issue #784). With the setting on, Gesher enables the DevTools protocol's
Fetch domain for that WebView (`FileOriginCors`): XHR and fetch requests pause
at the request stage and their responses at the response stage, those the app
supplies through `shouldInterceptRequest` included. Fetch filters reject the
resource type `Preflight`; WebView2 reports preflights, and `fetch()`, as XHR.
Each pause is answered on the WebView thread as soon as it comes. While the
main frame shows a file page (a remote page that frames one gets nothing; a
file frame nested in a remote frame of a file page is not told apart), a
preflight from the file origin (OPTIONS with `Access-Control-Request-Method`)
is answered as allowed (the method and headers asked for, credentials, cached
600 s), and a cross-origin XHR or fetch response to it gets
`Access-Control-Allow-Origin: https://gesher-file.example`,
`Access-Control-Allow-Credentials: true` and every other header exposed; when
the protocol refuses that answer, the request continues unchanged. Every other
pause continues unchanged, and pauses that come while the WebView closes are
continued by the host. The request itself still goes through WebView2 with its
cookies and cache.

Not covered: the server sees `Origin: https://gesher-file.example`, not
`null`, so a server that checks the origin itself still refuses; a
cross-origin redirect makes the next request's origin `null`, which gets no
relief; http URLs from the file page are mixed content (`setMixedContentMode`
is not applied); other requests that need CORS (EventSource, fonts, module
scripts, `crossorigin` images, scripts and styles), workers and cross-origin
frames. The WebView2 probe checks the mechanism (step 5).

For a page-initiated `intent:` navigation, Gesher lets the application's
`shouldOverrideUrlLoading` handle the original URI first. When it declines,
Gesher parses the URI with Android's `Intent.parseUri` and continues to a valid
HTTP(S) `browser_fallback_url`, or to the intent's HTTP(S) data URI when the
explicit fallback is unusable. The resolved destination is offered to the
application as a redirect before it loads. A default client can also use the
fallback. Unsupported or malformed targets keep the normal navigation failure
behavior; this path does not launch an external application or report that one
was launched.

The fallback is decided and issued in one WebView Looper task. New app loads,
stop/reload/history requests, destruction and an expired callback wait invalidate
older fallback work. Application-initiated `loadUrl` and other API navigations
retain their existing callback suppression. This is Gesher's handling of the
[web intent fallback convention](https://developer.chrome.com/docs/android/intents),
with the application's [navigation callback](https://developer.android.com/reference/android/webkit/WebViewClient#shouldOverrideUrlLoading(android.webkit.WebView,%20android.webkit.WebResourceRequest))
retaining control of the actual destination.

- `loadUrl(url, headers)`: `Navigate`, or `NavigateWithWebResourceRequest`
  with the extra headers; `javascript:` URLs run as scripts.
- `loadData`: a `data:` URL (the data percent-decoded, then base64), as
  Android loads it.
- `loadDataWithBaseURL`: with an http(s) or file base, the base URL is
  navigated to and its main document answered with the data (so relative
  URLs and the origin are the base's). Each of the WebView's own navigations
  of the base URL has its main-document request answered with the data once
  (a superseded load's request can come first, then the next load's; a
  reload asks again), until another load or a page's own navigation; any
  other request for the URL, such as a frame of the same URL, loads the URL
  itself, as on Android. The main document's resource URL is matched without
  its fragment, which is absent from the HTTP request; its path and query
  remain significant. Without a base URL, `NavigateToString`,
  its `file:///android_asset/` and `file:///android_res/` URLs (which
  Android's page loads, as Gmail's compose editor its script) made the
  file origin's.
- `postUrl` posts the data (form-encoded, as Android) with
  `NavigateWithWebResourceRequest`; other schemes load without it.

## The API surface

| API | On WebView2 |
|---|---|
| `loadUrl`, `loadData`, `loadDataWithBaseURL`, `reload`, `stopLoading`, `goBack`, `goForward`, `canGoBack/Forward` (from `HistoryChanged`), `getUrl`, `getTitle`, `getProgress` | as above |
| `WebSettings` | JavaScript (`IsScriptEnabled`), user agent (`Settings2.UserAgent`; the default is Android WebView's format with WebView2's Chromium version), zoom (`supportZoom` and `builtInZoomControls`: zoom keys and pinch), text zoom (text only: a document script multiplies every element's font size, `PageScripts.textZoom`), Safe Browsing (SmartScreen: `Settings8.IsReputationCheckingRequired`; no `onSafeBrowsingHit`), DOM storage (off: a document script removes `localStorage`/`sessionStorage`), `blockNetworkLoads`/`blockNetworkImage`/`loadsImagesAutomatically` (requests answered 403), `allowFileAccess`; the rest is kept and reported |
| `WebViewClient` | `shouldOverrideUrlLoading` (both forms), `onPageStarted` (`NavigationStarting`), `onPageFinished` (`NavigationCompleted`), `onReceivedError` (WebView2's web error status mapped to `ERROR_*`), `onReceivedHttpError` (HTTP status >= 400), `shouldInterceptRequest` (both forms, `WebResourceRequested` with a deferral), `doUpdateVisitedHistory`, `onRenderProcessGone`, `onReceivedHttpAuthRequest` (`BasicAuthenticationRequested`; the 401 completion and the retry's start are hidden: one page load), `onReceivedSslError` (`ServerCertificateErrorDetected`, `proceed` is `ALWAYS_ALLOW`), `onReceivedClientCertRequest` (`ClientCertificateRequested`; `proceed` selects the Windows store's certificate equal to `chain[0]`, `ignore` goes on without one) |
| `WebChromeClient` | `onProgressChanged` (10 at start, 30 on commit, 70 at DOMContentLoaded, 100), `onReceivedTitle`, `onConsoleMessage` (DevTools protocol `Runtime.consoleAPICalled` and `Runtime.exceptionThrown`), `onJsAlert/Confirm/Prompt/BeforeUnload` (`ScriptDialogOpening` with a deferral; WebView2's own dialogs are off; without a client answer the app's dialog is shown by the framework's `JsDialogHelper`, an AlertDialog in the WebView's Activity), `onShowFileChooser`, `onPermissionRequest`, `onGeolocationPermissionsShowPrompt`, `onCreateWindow`/`onCloseWindow` (see below) |
| `evaluateJavascript` | `ExecuteScript`; the result is JSON, as Android's |
| `addJavascriptInterface` | see below |
| `CookieManager` | WebView2's cookie manager (`setCookie` parsed with `HttpCookie`, `getCookie`, `removeAllCookies`, `removeSessionCookies`, `hasCookies`); before any WebView exists a hidden service controller provides it |
| `WebStorage.deleteAllData`, `clearCache` | `Profile2.ClearBrowsingData` (DOM storage kinds; disk cache) |
| `WebStorage.deleteOrigin` | `Storage.clearDataForStorageKey` with `file_systems,indexeddb`, limited to the HTTP(S) origin's first-party storage; preserves other origins, local storage, cookies and cache storage. Native URLMON parsing validates and canonicalizes tuple origins before queueing. Null, empty, malformed, opaque, file and custom-scheme origins do nothing. IDN hosts use ASCII Punycode. Chromium independently rejects invalid or opaque storage keys. Associated partitioned third-party data is not yet removed, unlike Chromium's Android framework implementation. |
| `DownloadListener` | `DownloadStarting`: WebView2's download is cancelled and the listener gets the URL, user agent, Content-Disposition, MIME type and length (Android's WebView never downloads itself) |
| `window.open`, `window.close` | `NewWindowRequested` with a deferral: with `supportMultipleWindows` (and a user gesture or `javaScriptCanOpenWindowsAutomatically`) `onCreateWindow` gets a `WebViewTransport` and the WebView put there becomes the window (`put_NewWindow`: `window.opener` works); otherwise the page opens in the same WebView, as Android's. `WindowCloseRequested` is `onCloseWindow` |
| Geolocation | navigator.geolocation in main frames from LocationManager (`GeolocationShim`, ADR 0058): the WebChromeClient decides per origin, positions are Windows' location service's or the app's test providers |
| Permissions | `PermissionRequested` with a deferral: iframes' geolocation to `onGeolocationPermissionsShowPrompt` (retained answers in `GeolocationPermissions`), camera, microphone, MIDI SysEx to `onPermissionRequest` (its default denies), autoplay by `mediaPlaybackRequiresUserGesture`, the rest denied |
| File chooser | DevTools `Page.setInterceptFileChooserDialog`: `<input type=file>` calls `onShowFileChooser` (`FileChooserParams` from the input); the Uris go in with `DOM.setFileInputFiles` (content: copied to the cache). Not handled by the app: a Windows file dialog (`IFileOpenDialog`, owned by the app's window, filters from `accept`) |
| `createWebMessageChannel`, `postWebMessage` | `GesherWebMessagePort`: native `MessageChannel` endpoints relay over `PostWebMessageAsJson` and `chrome.webview.postMessage`, including page-originated endpoint transfers; strings and typed ArrayBuffer payloads through the support-library boundary. See [message ports](#message-ports) for ownership and validation limits. |
| `copyBackForwardList`, `goBackOrForward(n)`, `clearHistory` | DevTools `Page.getNavigationHistory` (read after each history change), `Page.navigateToHistoryEntry`, `Page.resetNavigationHistory` |
| `findAllAsync`, `findNext`, `clearMatches`, `findAll` | `ICoreWebView2Find` when the runtime has it (its 1-based index is Android's 0-based ordinal), else a script (`PageScripts.find`, CSS Custom Highlights); `findAll` (synchronous) uses the script |
| `saveWebArchive` | DevTools `Page.captureSnapshot` (MHTML) |
| `capturePicture` | `CapturePreview` (waited for up to 3 s) drawn into a `Picture` of the view's size: what is shown, not the whole page |
| Accessibility | the WebView's AccessibilityNodeProvider: WebView2's UI Automation tree as virtual views (click, focus, set text, scroll); UI Automation clients reading the app's window find WebView2's own tree under the WebView's element (ADR 0058) |
| androidx.webkit (`WebViewCompat`) | Gesher's support library glue (`SupportLib`, ADR 0058): WebMessageListener, document-start scripts, ProxyController, multi-process query, the framework-backed features |

`ALGORITHMIC_DARKENING` supports `WebSettings` and the AndroidX settings boundary.
The setting defaults to false and enables Chromium's algorithmic darkening only
for a dark app theme targeting SDK 33 or later. Independently, the view's
`prefers-color-scheme` follows `isLightTheme` (missing means light). These are
per-controller CDP controls; they do not rewrite document styles or change a
shared browser profile. Commands for each control are serialized and coalesced
until completion. Author dark styles and `color-scheme: only light` remain in
effect. A rejected CDP command is logged, preserves the existing renderer state,
and can be retried on the next settings/theme update. This does not implement
Android's separate Force Dark rendering pipeline. The source-owned boundary and
actual renderer regression is recorded in
[the Otzaria WebView validation](research/otzaria-webview-validation-2026-11-06.json).

### Message ports

`PageScripts.PORTS` retains endpoints received in a native `MessageEvent.ports`
array and sends their transport identifiers to the Java provider. The provider
creates ordinary `WebMessagePort` receivers, so an application can reply, install
a callback, or transfer an unused received endpoint again. Nested transfers keep
their order and payload type. A received endpoint queues messages until a callback
is installed, following the
[Android WebMessagePort contract](https://developer.android.com/reference/android/webkit/WebMessagePort).
The existing Java-to-page and local transfer paths use the same ownership graph.

The page publishes the parent message before starting newly received native
ports. This preserves data already queued on a transferred endpoint: the
[HTML transfer steps](https://html.spec.whatwg.org/multipage/web-messaging.html#message-ports)
move that queue to the receiver, and WebView2 guarantees
[same-page message ordering](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2#add_webmessagereceived).
The provider validates the complete transfer list before admitting any endpoint.
App close, undelivered-message disposal, navigation and provider destruction
retire transport registrations. Fresh identifiers per document keep late cleanup
from targeting a subsequent document's ports.

The host checks run the actual Java endpoint/payload classes and extracted
provider methods with declared Handler and WebView2 adapters:

```sh
python3 tools/test_webmessage_ports.py --java-home "$JAVA_HOME" \
  --sdk-jar work/sdk-36/android.jar --framework-classes out/framework/classes \
  --core-classes out/coremod
python3 tools/test_webmessage_page_script.py
```

The second command executes the exact injected script with Node's native
`MessageChannel`, structured cloning and ArrayBuffer support; only the window and
WebView2 messaging surface are adapters. Both harnesses accept `--source-ref`
for old-source negative controls. The Windows feature fixture in
`tests/windows/webview/Features.ps1` additionally requires a real page-created
endpoint, queued data, a Java-to-page reply and app-side close before continuing.
Adding that gate does not establish its execution: actual Windows/ART results,
browser lifetime/GC behavior and a matching Android WebView oracle remain
required for full roadmap W02 acceptance. ArrayBuffer end-to-end acceptance also
remains pending.

### JavaScript interfaces

A host object `gesherBridge` (an `IDispatch` without type information,
`Bridge` in webview_host.cc) is added to every page. A document script
(`JsBridge.script`, `AddScriptToExecuteOnDocumentCreated`, replaced whenever
interfaces change, so they apply from the next page as on Android) defines
`window.<name>` with one function per callable method. For HTTP(S), each checks
the native `canPost()` capability. A cheap synchronous `prepareCall` host-object
call stores bounded arguments privately in a per-view native map and returns a
random, expiring, one-use ticket. It invokes no Java application method. The
page makes a synchronous same-origin XHR POST to
`/.gesher-js-bridge/<per-view UUID>`, with only this ticket in its body. Argument
values never enter an HTTP request, URL or normal request logs, including if the
browser abandons interception during host failure.

Native interception installs a denial, validates the view and request source,
consumes the ticket, and defers a valid call to the serialized Java worker.
The original HTTP request is neutralized before deferral. Replies are bounded JSON with no-store
and nosniff headers. Stale paths, shared/service-worker requests, malformed
requests, queue rejection, navigation, destruction and timeouts retain denial; bridge requests cannot
request ordinary network passthrough. The native runtime must support WebView2's
modern request-source filters; unsupported runtimes fail before posting data.
WebView2 classifies dedicated workers with their owning document, so a document
can delegate its per-view capability to one. Shared and service workers cannot
dispatch Java calls with it. The wrapper retires its ticket in `finally`,
including if browser CSP rejects the XHR. Navigation, expiration and destruction
also retire prepared calls. Native teardown retains a controller until pending
reply acknowledgments permit closing it; the focused live teardown regression
checks zero origin requests. No zero-packet guarantee is claimed for arbitrary
browser/host process crashes; such a request contains only an unusable ticket,
never the private arguments.
If a renderer never acknowledges a retiring reply, its inactive parked controller
is retained until process exit. There is no forced close timer that can reopen
the measured teardown race.

Browser CSP `connect-src`, synchronous-XHR policy and opaque-origin restrictions
are preserved. A blocked HTTP(S) bridge throws; it does not retry via another
origin or the legacy STA transport. The loopback tests do not establish that
every third-party login page permits this transport.

Other schemes retain
`chrome.webview.hostObjects.sync.gesherBridge.callJava(name, method, argsJson)`.
Both transports return `{"v": value}` or `{"e": message}` (an error is thrown),
with synchronous void/nonvoid ordering. WebView2's sync proxy reads `callJava`
as a property and then calls
what it got, so the property get answers an object whose default member makes
the call. (The method is not called `call`: the proxy is a function, whose
`.call` is `Function.prototype.call`.) Callable methods are public ones
annotated `@JavascriptInterface` (all public methods for target SDK 16 and
lower). Arguments convert from JSON to the method's parameter types
(String, the primitive types and their boxes); results back to JSON (other
objects become null).

Same-document primary-frame fragment changes also deliver `onPageFinished`
without `onPageStarted`, including hash-only `pushState`/`replaceState` and hash
removal. Path/query history changes update visited history without this extra
completion. This matches Android WebView's
[fragment-navigation classification](https://github.com/chromium/chromium/blob/main/content/browser/android/navigation_handle_proxy.cc)
and lets clients observe completion URLs such as `#close`.

## The loader

The Java provider loads `libgesher_webview_bridge.so` by absolute path beside its
boot `gesher-app.jar`. This is a PE DLL built by the `gesher_webview_bridge`
CMake target, with an explicit `JNI_OnLoad` export and no builtin registration.
Building `dalvikvm` also builds this required shared dependency, which the normal
artifact collector and installer ship. There is no search-path or legacy
fallback when it is missing. The legacy `libgesher_webview.so` builtin remains
for older providers; it cannot shadow the new distinct library name.

The WebView2 SDK is the NuGet package `Microsoft.Web.WebView2` 1.0.4258.31,
pinned by SHA-256 in `cmake/webview2_sdk.cmake` and downloaded at configure
time (`WebView2.h` and the loader libraries). `WebView2.h` builds with
llvm-mingw as it is, with two compat details: an `EventToken.h` that includes
mingw-w64's `eventtoken.h` (the cross build's file system is case-sensitive),
and its MIDL pragmas silenced; its IIDs are `selectany` definitions in the
header. COM callbacks are a small template (`com_util.h`, no WRL).

The shared bridge and legacy builtin link the SDK's **WebView2LoaderStatic.lib**
(MSVC-built COFF objects that use Chromium's libc++ with MSVC's name mangling). The few pieces
of Microsoft's C++ runtime it needs and llvm-mingw lacks are in
`msvc_shims.cc`: `operator new/delete` variants and `std::nothrow` under
MSVC's decorated names, libc++'s `__libcpp_verbose_abort`, MSVC's thread-safe
static initialization (`_Init_thread_header/footer` and the native TLS
`_Init_thread_epoch`), Control Flow Guard's `__guard_dispatch_icall_fptr` and
weak `/GS` cookie functions. Everything else comes from UCRT and the import
libraries. `GESHER_WEBVIEW2_LOADER=dll` builds the other way, loading
`WebView2Loader.dll` from dalvikvm's directory at run time; the probe builds
both (`webview2_probe.exe`, static; `webview2_probe_dll.exe`).

## The runtime and the user data folder

The Evergreen WebView2 Runtime is part of Windows 11 and of current Windows
10; GitHub's windows-2022 and windows-2025 images have it (131.x and 155.x
when this was written). `tests/windows/webview/Runtime.ps1` prints its
version from EdgeUpdate's registration and installs it with Microsoft's
bootstrapper when it is missing. The installer offers a task that does the
same (`Check: not WebView2Installed`, `DownloadTemporaryFile` of the
bootstrapper, `/silent /install`, per user without elevation). Without a
runtime, WebViews stay empty and gesher-app logs why; apps do not crash.

**A failed WebView2 process.** `ProcessFailed` reaches the app as
`WebViewClient.onRenderProcessGone` (`didCrash()` true). The log line names the
failure kind and, in brackets, what the runtime says about it, each field only
when the runtime gives it (`ProcessFailedDetail` in `webview_host.cc`):

- `reason`, `exit`, `process` (`ICoreWebView2ProcessFailedEventArgs2`): the
  `COREWEBVIEW2_PROCESS_FAILED_REASON` as a number, the exit code (an NTSTATUS,
  such as `0xc0000005` for an access violation or `0xc0000022` when the sandbox
  denied something) and the process's description;
- `module_file` and `module`
  (`ICoreWebView2ProcessFailedEventArgs3::FailureSourceModulePath`): the file
  name and the full path of the module (DLL or EXE) the crash happened in, when
  the runtime can tell; it tells a crash in WebView2's own code from one in a DLL
  that something else injected into the process;
- `crash_reports` (`ICoreWebView2Environment11::FailureReportFolderPath`): the
  folder where WebView2's Crashpad writes this environment's crash reports
  (minidumps), normally `EBWebView\Crashpad\reports` under the user data
  folder; only for a browser exit (kind 0), a renderer exit (kind 1) or a
  failure whose reason is a crash (3), not for every utility, GPU or
  unresponsive event.

The fields come in this order, the paths last, and the bracket comes last on the
line, for example `WebView2's process failed (kind 0); the app did not handle it
[reason=3 exit=0xc0000005 process=... module_file=example.dll
module=C:\...\example.dll crash_reports=C:\...\EBWebView\Crashpad\reports]`
(`WebViewProcessFailure`'s message, which the crash report carries, ends the
same way). The filtered diagnostics export
([logging.md](logging.md#filtered-export-from-the-control-center)) cuts a line
from its first path to its end, so it keeps the kind, whether the app handled
it, `reason`, `exit`, `process` and `module_file`, and drops `module` and
`crash_reports`; the full export keeps the paths. The fields only add to the
log line: how a failure is handled does not depend on them.
`tests/native/webview_document_script_test.cc` checks them with fake event args
and environments at each interface level.

After a browser process exit the native side drops the dead shared
environment, and the hidden host that answers `CookieManager`/`WebStorage`
calls without a live WebView is replaced on its next use, so an app that
handles the failure (returns true) and creates a new WebView gets a working
one. When the app does not handle a browser exit (kind 0)
or a renderer exit (kind 1), Android ends the app's process; Gesher raises
`WebViewProcessFailure` through the main Looper, so the process ends through
its ordinary uncaught-failure path (exit 1). A WebView on another Looper throws
it on the main thread, ahead of its queued messages (a throw on its own thread
would end only that thread: Gesher's default uncaught-exception handler logs,
unlike Android's). Other kinds (an unresponsive renderer, a frame's, utility or
GPU process) are only logged. Gesher does not reload the page, recreate the
WebView or replay a request. The desktop crash notice may offer to start the
whole app again, only after the user explicitly agrees and only as a new launch,
for installed apps through the device's authority (maintainer decision,
[app-crash-notices.md](app-crash-notices.md)).

The user data folder is the app's `app_webview` directory (as Android's
WebView), under the package's data directory, so each app has its own
cookies, cache and storage. A process that calls
`WebView.setDataDirectorySuffix(suffix)` gets `app_webview_<suffix>`, and the
suffix follows Android's rule: only a `/` is rejected (SmartThings passes its
process name, `com.samsung.android.oneconnect:Core`). The directory keeps that
name whenever Windows can hold it apart from other names: gesher-base stores
`:` and the other reserved characters as private-use characters (ADR 0083), so
the app lists the name it chose, and WebView2 gets the encoded Windows path. A
suffix Windows cannot hold that way gets an escaped name: a `\`, a NUL, a
trailing dot or space, a private-use character that gesher-base reads back as a
reserved one (U+F000 plus a reserved character), an unpaired surrogate, a
leading `%`, or a name over 128 UTF-16 units. That limit keeps WebView2's own
files (`EBWebView\Default\...`, several levels deep) clear of Windows' path
limits; NTFS itself allows 255 per name. The escaped name is `app_webview_%` and
the suffix with each character other than `a-z`, `0-9`, `-`, `_` and a
non-final `.` as `%XXXX`; when that part is over 64 characters the name is
`app_webview_%#<SHA-256 of the suffix>` (78 characters). Distinct suffixes never
share a directory, including with the existing directories described below.

The name can depend on what the data directory already holds, not only on the
suffix:

- NTFS folds case, so a suffix that differs from an existing profile's name
  only in case gets its escaped name. Whichever spelling created its profile
  first keeps Android's name.
- Gesher once accepted fewer suffixes, and some it accepted are now escaped.
  A suffix of 117-243 units that it kept under Android's name keeps that
  profile when it exists under exactly that name: Gesher now creates no name
  longer than 128 units, so no other suffix can own such a directory. The
  others are not reused, because their old names are names Gesher now gives
  other suffixes: a leading `%` (the escaped names), U+F000 plus a reserved
  character (the reserved character's own spelling), and an unpaired surrogate.
  An app that used one of those suffixes starts its WebView profile afresh; the
  old directory stays in its data directory.

The mapping is `WebViewDataDirectory.java`, tested by
`tests/webview-data-directory` and `tests/windows/run-webview-lifecycle.ps1`.

Chromium's occlusion tracking is off
(`--disable-features=CalculateNativeWinOcclusion`), so a WebView keeps
drawing in a window that is covered or off the desktop;
`$GESHER_WEBVIEW_ARGS` adds browser arguments. It reaches only apps that run
in the ordinary (unprotected) runtime: the protected runtime builds each app's
environment from its own fixed list and an allowlist of the settings its
clients may pass (`Session::Environment` and `Session::AllowedEnvironment` in
`compat/usb_storage/protected_runtime_session.cc`), and
`GESHER_WEBVIEW_ARGS` is in neither, so a protected app, isolated or not, never
sees it, and setting it cannot change how WebView2 starts there.

### Proxy settings and local content filters in the protected runtime

An isolated protected app's WebView2 runs under the private runtime account,
whose own Internet Options are not the user's. Without an app's
`ProxyController` override, its environment therefore gets the desktop user's
Windows proxy settings as Chromium switches, and nothing else:
`DesktopProxyArguments` in `webview_host.cc` reads `proxy.properties` from the
desktop resources the authority publishes from the actual desktop user
(`DesktopResources`, also Android's default proxy through `WindowsProxy`), and
`ChromiumArguments` (`compat/net/desktop_proxy_settings.h`) turns them into one
mode: a PAC script's URL (`--proxy-pac-url`), else a proxy server with its
bypass list (`--proxy-server`, `--proxy-bypass-list`, WinHTTP's own strings,
which Chromium parses as it parses Windows' settings), else
`--proxy-auto-detect` when automatic detection is on, else `--no-proxy-server`.
Windows itself tries detection, then the script, then the server, each falling
back to the next; Chromium's switches select one mode, so the script and a
configured server come before detection (as `WindowsProxy` does), which matches
the desktop on networks without WPAD. Each value is one double-quoted argument
that Windows' command-line parser (`CommandLineToArgvW`, which Chromium uses)
must give back whole, so a value containing a quote, a backslash (which would
escape the closing quote and let the next value add switches of its own) or a
control character is not used as a switch: such settings add no switches at
all, WebView2 then uses the runtime account's own settings, and the log says the
settings could not be used. `desktop_proxy_settings_test` checks the switches
with the real parser. The log names the mode, never the values. Unisolated apps
(the desktop user's own identity) and the ordinary runtime get no switches:
WebView2 reads that user's settings itself.

The switches are fixed when the app's WebView environment is created (the first
WebView of the process; a refresh of the publication in progress is waited for
up to 2 seconds). A later change of the desktop user's proxy settings reaches
the app's WebView after the app restarts, while the WFP permits below follow
the change at once.

A proxy server or PAC script on this PC (a local content filter) is on
loopback, which an app reaches only with the PC-localhost grant. Without that
grant the protected runtime still admits, from the app's AppContainer, exactly
the loopback TCP endpoints the desktop user's settings name, and connections a
transparent filter's kernel-mode WFP redirector sent to loopback
(docs/sandbox.md, "Desktop proxy and local content filters"): any loopback TCP
port that a kernel-mode redirector chose, whether a content filter's, a VPN or
zero-trust client's or an antivirus web shield's. The filter or proxy then
forwards the app's traffic according to its own policy, which can include LAN,
PC-address and loopback destinations that Gesher would otherwise block for the
app. A PAC script's own address is admitted; the proxies the script returns for
a URL, and WPAD's, are not known in advance and are not admitted, so a PAC
script that answers with a server on this PC needs that server in the settings'
proxy server too, or the app's PC-localhost grant.

Only loopback proxies are admitted by those permits. A proxy elsewhere is
given to an isolated app's WebView only when the app's own network rules reach
it; otherwise the app's WebView gets no proxy switches at all and uses the
private runtime account's own Windows settings, as it did before the desktop
settings were given to WebView2: usually that means connecting directly, or
through what WPAD finds where the network offers it (automatic detection is
Windows' default for an account). The log says "a proxy or PAC script this
app's network access does not reach".
`ChromiumArguments` with the app's `Reach` (`DesktopProxyArguments` reads the
grants from the process's AppContainer token: `gesherInternet`, `gesherLan`,
`gesherHostLoopback`) judges the host of the PAC script's URL in PAC mode, or
of every server of the proxy list in server mode (`direct://` names none), by
the same rules as `NativeNetworkPolicy`:

- nothing without INTERNET;
- the loopback endpoints the permits admit (`localhost`, `127.0.0.0/8`, `::1`;
  all of a host's endpoints, within the 16 admitted): INTERNET suffices; other
  loopback (another scheme's or a 17th endpoint, `*.localhost`) needs the
  PC-localhost grant;
- the PC's own addresses, and its own names (NetBIOS, DNS host and fully
  qualified names, and the host name with `.local`; not resolved): the
  PC-localhost grant (the LAN grant does not reach them);
- the LAN: the private ranges NativeNetworkPolicy always blocks (`0/8`,
  `10/8`, `100.64/10`, `169.254/16`, `172.16/12`, `192.168/16`, `224/3`,
  `fc00::/7`, `fe80::/10`, `ff00::/8`, IPv4-mapped addresses as IPv4), the
  PC's on-link subnets, and, when a name cannot be resolved (below), names
  that only the LAN resolves (a single-label name, `.local`, `.home.arpa`):
  the LAN grant;
- any other address, or a name that cannot be resolved: INTERNET suffices;
- a host Gesher cannot judge without resolving it the way Chromium might (a
  numeric IPv4 form other than a dotted quad such as `127.1`, a name with
  escapes or non-ASCII characters, an IPv6 literal it cannot parse, a PAC URL
  that is not `http` or `https`, `::`, or an address, literal or resolved,
  when the PC's address table cannot be read): only with every grant.

Any other name (`proxy.corp.example`, `proxy.lan`, `desktop-pc.lan`, `wpad`)
is resolved, in the app's own AppContainer, with Windows' resolver
(`GetAddrInfoExW`, both address families, every name space: DNS, LLMNR,
NetBIOS and mDNS, as Chromium's system resolver looks a proxy's name up;
`compat/net/system_resolver.h`), and every address it gives is judged as an
address literal would be (an address on loopback as the same address written in
the settings: admitted only for an endpoint the settings name with that address
and port). The name is reached only if every one of its addresses is: Chromium
may connect to any of them, in both families and in the resolver's order, so
the switch is given only when no choice can be blocked; a name with a public
and a LAN address needs the LAN grant. A name is resolved once per judgment,
and only when the answer can matter (with INTERNET, without both the LAN and
PC-localhost grants). All the names of the settings share 1.5 seconds; a lookup
that fails, gives no address or does not finish in the time left (it is then
cancelled) leaves the name to the rules above, by the name alone. The answer is
the one at the time the WebView environment is created: a proxy whose name
later resolves elsewhere (or a change of the PC's on-link subnets) is judged
again when the app restarts, while the WFP rules follow such changes at once.
Chromium itself treats only `localhost` and `*.localhost` as loopback without
resolving (`net::IsLocalHostname`); names such as `localhost.localdomain` or
`localhost6` are resolved like any other name.

The grants are read from the token of the process the WebView starts in.
Changing an app's grants closes its running instances (docs/sandbox.md, "Network
access"), so the next launch's WebView is judged with the new grants. The mode
is chosen first, as above: an unreachable PAC script gives no
switches even when a reachable server is also configured. Automatic detection
and no proxy are given unchanged (WPAD's answer is not known in advance), and
an app's own `ProxyController` override still comes first. Unisolated apps are
not judged (their WebView reaches what the desktop user does).

Certificates: WebView2 verifies TLS with Windows' certificate stores as the
private runtime account. That account's `CurrentUser\Root` is its own, so a
filter's root certificate installed in `LocalMachine\Root` (where content
filters usually install it) is trusted, and one installed only in the desktop
user's `CurrentUser\Root` is not. Gesher does not relax TLS verification for
it; installing the certificate in `LocalMachine\Root` makes such a filter's
pages load. (Android's own TLS, Conscrypt, reads both stores from the desktop
resources.)

### Text services and mouse clicks in isolated apps (issue #915)

In an isolated app, WebView2's browser process (a child of the app, with its
AppContainer token and desktop) can close with `0xc0000005` on the first mouse
click in a page. The reporters' dumps (WebView2 159) show
`EmbeddedBrowserMainDesktopWindowTreeHostWin::RefocusTextInputClientIfNecessary`
using `ui::TSFBridge::GetInstance()` without checking it: Chromium creates the
bridge only when Windows' text services (TSF) start on the browser's UI thread,
and they do not start in the isolated process. Gesher's own TSF adapter fails
there too (`gesher-ime: TSF attach failed 0x80004005 at <step>`). Unisolated,
the same app works. Chromium has no switch that creates the bridge without TSF;
whether a WebView2 feature controls the unchecked call is not known.

Both reporters' logs on 0.4.6 showed why: `window hook denied (error 5), TSF
failed at CoCreateInstance(CLSID_TF_ThreadMgr) (0x80004005)` and
`gesher-ime: TSF attach failed 0x80004005`. TSF sets window hooks on its own
threads, and a window hook needs `DESKTOP_HOOKCONTROL` on the thread's desktop,
which the isolated app's desktop handle lacked. `PrepareRuntimeDesktop` now
grants it to the private identity and the runtime capability on the user's
desktop, with the other rights isolated apps already had (the masks are in
`compat/usb_storage/runtime_desktop_access.h`).

When an isolated app creates its first WebView2 environment, a thread of its
own still checks whether it can set a window hook and start TSF as Chromium
does (`compat/input/text_services_check.h`) and logs the result. Nothing waits
for that thread, so the WebView's thread is never held up by the check, and
the line can come after the environment's own. Without the right it reads, for
example:

```text
gesher-webview: text services in this app's container: window hook denied (error 5), TSF failed at ITfThreadMgr::Activate (0x80004005); WebView2 may close on a mouse click (issue #915)
```

`probes/windows4/text_services_desktop_probe.cc` (the `windows4-probes`
workflow) repeats the check on a thread that joins its own desktop with only
the access isolated apps had before, then with `DESKTOP_HOOKCONTROL` added.

#### When the hook is allowed and TSF still fails

On a Windows client with the grant, an isolated app logged `window hook
allowed, TSF failed at CoCreateInstance(CLSID_TF_ThreadMgr) (0x80004005)`, and
WebView2 still closed on a click. `CLSID_TF_InputProcessorProfiles`, served by
the same `msctf.dll`, is created just before that call, so COM finds msctf:
the thread manager's own setup fails. The probe above starts TSF on GitHub's
runners, but its isolated app runs as the runner's own account, the account
that the session's `ctfmon` and Explorer run as. A real isolated app runs as
the private runtime account (a different user, with its own logon session,
profile and registry hive), in an AppContainer on the desktop user's desktop.
What TSF's setup shares with the session, or checks about the logon, is
therefore the first suspect: the
`CTF.*` and `MSCTF.*` objects in the session's `BaseNamedObjects`, which
other processes of the session created for their own account and which the
private account may neither open nor create (it is granted only query and
traverse on that directory), and `ctfmon`'s `msctf.server*` port. The private
account's own CTF settings (`HKCU\Software\Microsoft\CTF`, the keyboard
layouts and language list of a profile that never signed in interactively),
which an AppContainer cannot create, come next.

So when the check fails, the same thread also logs what TSF's setup found
(`compat/input/text_services_environment.h`), without changing anything:

```text
gesher-webview: text services details: TF_CreateThreadMgr 0x80004005 (last error 5, status 0xc0000022), multithreaded CoCreateInstance 0x80004005; session 1, WinSta0\Default, AppContainer, integrity 0x1000, logon groups service+logon-id, 2 keyboard layouts
gesher-webview: text services objects: session objects: 412 entries, 9 of text services; 1 named for this account or package: Mutant CTF.(name)1<this account> granted 0x1f0001; others: Mutant CTF.* 4 (error 5 x4), Section CTF.* 3 (1 opened, error 5 x2), ALPC Port MSCTF.* 1 (1 not opened)
gesher-webview: text services container: container objects: 3 entries, 0 of text services
gesher-webview: text services settings: HKCU\Software\Microsoft\CTF error 2, ..., HKLM Disable Thread Input Manager absent
```

(An example of the form, not a recorded log.) The details line gives the
thread manager made without COM (`TF_CreateThreadMgr`), with the Win32 error
and NTSTATUS msctf left, the same class made in a multithreaded apartment,
and the token's logon groups. The private runtime account's token comes from
its service's logon, so it carries `SERVICE` and not `INTERACTIVE`. IMM32's
TSF start-up (as ReactOS's reimplementation of it reads) checks for an
interactive logon; whether Windows' msctf checks it before making a thread
manager is not known, so it is a second suspect, independent of the objects.
The runners' baseline shows which groups a token that starts TSF has there.
The objects line lists the TSF entries of the session's `BaseNamedObjects`,
and the container line, on its own so a long session listing never cuts it,
those of the app's AppContainer directory. Entries named for this account or
package come first, one by one, each with what this token is granted on it
(`MAXIMUM_ALLOWED`) or the error; the others are counted by type and prefix
(`CTF.` or `MSCTF.`, any case) with how their opens ended (ports are not
opened). Every SID in a name is written as `<this account>`, `<this
package>` (only when it is exactly that SID) or `<another SID>`. The
settings line says whether this account's CTF, keyboard layout and language
keys exist and open (with key and value counts only) and reads the
`Disable Thread Input Manager` switches. No value data, layout or language is
logged. The report changes no setting or object, but it loads `msctf.dll` if
the process had not (and leaves it loaded), and it can take up to 2 seconds:
it waits that long for the multithreaded creation, and a thread still stuck
in it is left running for the rest of the process.

The same report runs in two CI places. `windows4_text_services_environment_test`
(the `windows4-probes` workflow) checks that no SID is written and records the
working baseline for the runner's own account outside a container (there it
requires `TF_CreateThreadMgr` to succeed; the multithreaded creation is only
printed, as no runner has shown yet what it gives); the hook
isolation probe prints it for its AppContainer of the runner's account
(`ISOLATED-TSF-ENV`, `-OBJECTS`, `-CONTAINER`, `-SETTINGS`). And the actual protected
runtime launch test (`tests/native/usb_protected_launch_test.cc`, `ci.yml`)
runs the check in its guest, the actual private identity's lowbox on the
runner's desktop after `PrepareRuntimeDesktop`, and prints
`Protected text services (diagnostic): ...`. That line is not a gate: it shows
whether TSF starts for the private account on Windows Server.

#### What `DESKTOP_HOOKCONTROL` allows, and what qualifies it

The right is not limited to the holder's own threads. With it, an isolated app
may also ask Windows for low-level keyboard and mouse hooks (`WH_KEYBOARD_LL`,
`WH_MOUSE_LL`), which see input on the whole desktop, and for hooks on every
thread of the desktop (`WH_GETMESSAGE`, `WH_KEYBOARD`, `WH_CBT` and the like
with no thread) or on another process's thread, which Windows serves by
loading the app's hook DLL into those processes. Without further barriers,
that would let an isolated app read keystrokes and messages meant for other
programs. What is expected to stop that is Windows': an isolated app runs in an
AppContainer at Low integrity, and User Interface Privilege Isolation (UIPI)
does not let a lower-integrity process hook a higher-integrity one. That does
not separate isolated apps from each other: all of them run at Low integrity,
possibly as the same account. Isolated apps' own processes are started with
extension points disabled (`AuthorityLaunch`), so Windows does not load another
app's hook DLL into them; their WebView2 child processes are not.

`probes/windows4/hook_isolation_probe.cc` (the `windows4-probes` workflow,
`windows4_hook_isolation_probe`) is meant to qualify the right on Windows Server
2022 and 2025. It grants the runtime capability exactly the production station
and desktop masks on the runner's desktop and makes the probe's folder
readable by the runtime capability, as the runtime folder is, so every
isolated app can read its hook DLL (the worst case). Its isolated app is an
AppContainer process with every capability isolated apps and system_server
are given. It runs twice: once started with extension points disabled, as
isolated apps are, and once without, as their WebView2 children run in the
same AppContainer, so either can be the one asking for hooks. Every check
below about the isolated app and its hooks applies to both runs, and each run
asserts its own extension-point state. Each run has three new victims, each
showing a window: a medium-integrity process, and a second isolated app
(another AppContainer and package SID, the same capabilities and desktop
grant) run once with extension points disabled, as isolated apps start, and
once without, as their WebView2 children run. It asserts:

- the grant decides: with the same grant minus `DESKTOP_HOOKCONTROL`, the
  isolated app cannot hook even its own thread, and TSF fails at
  `CoCreateInstance(CLSID_TF_ThreadMgr)` (`0x80004005`), as in the reporters'
  logs; with the production grant on that same desktop it hooks its own thread
  and starts TSF, so only `DESKTOP_HOOKCONTROL` differs. These controls run on
  a desktop the probe makes, first in a window station of its own and
  otherwise in the runner's window station, whose DACL holds only SYSTEM, the
  runner's account and the runtime capability's grant, with the runner
  desktop's integrity label; a station of the probe's own likewise grants the
  runtime capability only the production station mask, and the isolated app's
  station access is checked too. They are needed because GitHub's runners' own
  desktop grants an AppContainer every desktop right through entries of its
  own, which users' desktops do not (their logs show the hook denied). The
  control is mandatory wherever the probe can make such a desktop. On a runner
  where it cannot (GitHub's runners have refused one with
  `ERROR_NOT_ENOUGH_MEMORY`), the control cannot be reproduced there: the
  probe reports the desktop creation errors and that the runner's desktop
  grants `DESKTOP_HOOKCONTROL` through its own DACL, and reports these control
  checks without asserting them; `windows4_text_services_desktop_probe` shows
  on that runner that the grant decides (window hook denied, error 5, with an
  isolated app's desktop access; allowed with `DESKTOP_HOOKCONTROL` added).
  Every isolation check below, and the production grant's own-thread hook and
  TSF checks, stay mandatory either way. The control also runs on the runner's
  desktop; there it is asserted only if that desktop leaves the right to the
  grant, and otherwise the probe reports the desktop's DACL;
- with the production grant it hooks its own thread's messages
  (`WH_GETMESSAGE`) and starts TSF (`CoCreateInstance(CLSID_TF_ThreadMgr)`,
  `ITfThreadMgr::Activate`, as Chromium does);
- `WH_JOURNALRECORD` and `WH_JOURNALPLAYBACK` are refused;
- `WH_KEYBOARD_LL` and `WH_MOUSE_LL` are refused, or see no input at all while
  each victim in turn is made the foreground window and is sent keystrokes and
  mouse moves with `SendInput`;
- `WH_GETMESSAGE`, `WH_KEYBOARD`, `WH_CBT`, `WH_CALLWNDPROC`,
  `WH_CALLWNDPROCRET`, `WH_MOUSE`, `WH_SHELL`, `WH_DEBUG` and
  `WH_SYSMSGFILTER`, each both global and on each victim's thread, are refused
  or never run in a victim: the hook DLL never loads into a victim and none of
  its hook procedures is called there, while each victim is posted and sent
  messages, gets that input, creates a child and a top-level window and calls
  `CallMsgFilter`.

Every one of those triggers must be seen to reach every victim, whether or not
the hooks were refused; otherwise the probe fails, since it could not tell a
refused hook from one that had nothing to observe. As positive controls, each
victim also sets a hook of each of those types on its own thread, with a
procedure in its own executable, and each must be called: that shows the
triggers reach a hook of that type in that victim, not only its message
queue. `WH_SYSMSGFILTER` can only be set globally, so it has no thread-scoped
control. Its control is a `WH_MSGFILTER` hook, which the same `CallMsgFilter`
calls run after any `WH_SYSMSGFILTER` hooks. That shows that `CallMsgFilter`
ran the filter hook chain in the victim, but not that a `WH_SYSMSGFILTER` hook
specifically would have been called there. For `WH_KEYBOARD_LL` and
`WH_MOUSE_LL`, delivery is shown by the input reaching each victim's window;
the probe has no low-level hook of its own to compare with. So a runner without an
interactive desktop, where `SendInput` and foreground changes do nothing, fails
the probe. GitHub's hosted Windows runners run jobs in a signed-in user's
interactive session; the touch injection in [input.md](input.md), which needs
one, runs on both. The victims report before the isolated app unhooks, and the
hook DLL records a load in the victim's own memory from `DllMain`, so a load
that Windows undid again still counts. Where the fixture differs from
production it is permissive: every process runs as the runner's own account,
so no account boundary helps.

The probe changes the desktop's, the window station's and its folder's DACLs,
adds two AppContainer profiles and may create a window station and a desktop
of its own, which it closes and checks are gone once its controls exit. Before changing anything it
saves how to undo that beside itself (`windows4_hook_isolation.restore`); it
undoes it at its end, and `run-standalone.ps1` runs it again with `--restore`
afterwards, so a run that a timeout killed is undone too. The file records the
session ID and logon SID it was written in. Its own window station and
desktop, if a killed run left them (still held by the probe's processes), are
undone by ending this probe's processes that have windows on them and waiting
for them to go. Station and desktop
names mean something only in their own session, so their records from another
session are skipped, and the probe reports that. If a leftover file from an
earlier run cannot be undone, the probe fails and stops before changing
anything, keeping that file for another try.

What it does not cover: input typed into the isolated app's own windows,
which that app receives anyway; and hooks from processes that are not isolated
apps.

## Tests

- **The probe** (`probes/webview/webview2_probe.cc`, built by
  `.github/workflows/webview.yml` in minutes, without AOSP): the runtime's
  version through the loader; HTML whose script calls the bridge host object
  synchronously, read back with `ExecuteScript`; `CapturePreview` decoded with
  WIC; `PrintWindow(PW_RENDERFULLCONTENT)` of the window showing the WebView
  at its bounds over the window's own red; a page served from
  `https://gesher-file.example/` by a deferred `WebResourceRequested`.
- **Process failures** (`tests/native/webview_process_failure_test.cc`, built
  by `probes/webview` as `webview_process_failure_test.exe`; run by
  webview.yml's probe job and `37-webview.ps1`, on the installed runtime, with
  an isolated user-data folder and no mocks): the production `Host` loads local
  HTML and runs JavaScript, then DevTools `Page.crash` must give its renderer
  `kProcessFailed` (exactly one, kind 1, no kind 0) and `Browser.crash` its
  browser `kProcessFailed` (kind 0 must be seen; other kinds may accompany it).
  The failed Host stays alive for a bounded 4 second observation window with its
  messages pumped: no ready, page, source, content, DOM or title event may
  follow the failure (Gesher replays nothing); this window is a negative
  observation, not a delay that hides a failing operation. In the browser phase
  one global cookie read then runs while the failed visible Host is still alive
  and must succeed, which covers the live-host selection that skips a WebView
  whose browser process exited and replaces the dead hidden service host. The
  test then destroys and recreates hosts itself, as an app that handled the
  failure does; a new host after the browser's death must be ready and run
  JavaScript with no `ShutdownIdle` in between, and the replacement hidden
  service host must still work with no visible host. The process events are the
  assertions (the crash commands may not complete; their completion is printed
  also when the event is missing); a missing runtime, an unsupported command or a
  missing event fails. The APK cases (`ProcessFailureActivity`,
  `tests/windows/webview/ProcessFailure.ps1`) cover the app's callback, the typed
  whole-app failure (renderer: kind 1; a browser crash may report the renderer
  first, so that case accepts kind 0 or 1 and only the native probe asserts kind
  0), and a new WebView plus cookie operations through the hidden service after it
  was destroyed. They do not by themselves prove that nothing is replayed: the
  view is destroyed inside the callback.
- **webapp.apk** (`tests/apps/webapp`, built by webview.yml from the
  framework job's artifacts; `tests/windows/tracks/37-webview.ps1`), in a
  single process and on the Gesher device: see the script's header and
  "Status". A blue 40x40 view over the asset WebView (right edge, 220 px
  down) must read back blue: its place is cut out of the WebView2 window.
- **e2e**: org.billthefarmer.notes (tests/e2e/apps.json) edits a note through
  its floating button over the WebView and renders it.
- `GESHER_WEBVIEW_DEBUG=1` logs each placement and, after each page load, a
  summary of `CapturePreview`'s picture (size, center color).

## Status and next steps

### Done and CI-verified

- The probe on windows-2022 (runtime 131.0.2903.86) and windows-2025
  (155.0.4283.62), both loader variants (webview run 40128694232):
  `PASS  webview2: the loader finds the WebView2 Runtime ...`,
  `PASS  webview2: HTML with a script calling the bridge host object
  synchronously, ExecuteScript returns "probe|{\"v\":5}"`,
  `PASS  webview2: CapturePreview 400x300, green (0x00ff00)`,
  `PASS  webview2: PrintWindow(PW_RENDERFULLCONTENT): 0x00ff00 in the
  WebView's bounds, 0xff0000 above them`,
  `PASS  webview2: a page served by WebResourceRequested (deferred), blue`.
- webapp.apk in gesher-app on both runners, single process and the Gesher
  device (ci run 40135241966, tip 93a384e): `PASS  gesher-app: webapp.apk's
  WebViews on WebView2 (child windows of its Win32 window at the views'
  bounds, moved and hidden with them): an asset page whose script calls a
  @JavascriptInterface method, console, alert through WebChromeClient,
  shouldInterceptRequest and shouldOverrideUrlLoading, evaluateJavascript
  returns values, onPageFinished; a remote https page; cookies; the window
  read back with PW_RENDERFULLCONTENT (single process)` and the same
  `(webapp.apk's app process)`; package green.
- Views over a WebView cut out of its WebView2 window, on both runners in
  both modes (ci run 40138367211, b434e2d): `INFO  webapp.apk read back
  (400x800, PW_RENDERFULLCONTENT): header red 60000 of 60000, asset WebView
  green 116800 of 118400, green above it 0, blue view over it 1280 pixels`,
  `gesher-webview: 1 view(s) over the WebView cut out of its window, the
  first 360,220-400,260`, and the webapp PASS lines (now "..., a view over
  one cut out of it)").
- e2e (same run): `PASS  e2e: org.billthefarmer.notes 1.41 (Notes) installs,
  draws its first frame (not blank), reacts to input, closes and its process
  ends`: the edit button (344,744) over the WebView, keys, accept; the log has
  the cut-out and `first page loaded: file:///`. Its SHA-256 is pinned.

### webview2 track (ADR 0050)

- webapp.apk's `FeaturesActivity` (tests/windows/webview/Features.ps1, a
  local HTTP/HTTPS test server in the test's process), ci run 40198256072 on
  windows-2025 (runtime 155): `PASS  gesher-app: webapp.apk's
  FeaturesActivity on WebView2: WebMessagePorts both ways, find in page,
  capturePicture, geolocation and camera/microphone permissions (granted and
  denied), window.open into the WebView onCreateWindow gave and window.close,
  onShowFileChooser and the Windows file dialog (clicked with real mouse
  input (SendInput)), text zoom (text only), Basic authentication, postUrl
  with a body, a certificate error and a client certificate request, the
  back/forward list, an MHTML web archive, a round button cut out of the
  WebView2 window by its outline and clicks (real mouse input (SendInput))
  inside and outside its circle`, with `INFO  features read back: button
  center #0000ff, its corner #00ff00, inside its right edge #0000ff, beside
  it #00ff00`, `gesher-webview: 1 view(s) over the WebView cut out of its
  window: oval 300,300-360,360` and `INFO  features: UI Automation of the
  WebView2 window: found: ControlType.Pane 'Gesher features'`. Final run
  after merging phase4/integration 8bfb83f: ci run 40216380541 at 55ab46a,
  green on both runners (the same FeaturesActivity PASS line on windows-2025
  and windows-2022, the webapp PASS lines in both modes, e2e Notes PASS).
- Runtime 131 (windows-2022): a real click on the app's view in a cut-out
  waits in the app window's thread until something wakes it (the thread's
  input queue is attached to the WebView2 windows', and the wake goes
  elsewhere); the test posts WM_NULL after 20 s and says so (`INFO  features:
  no click on the button after 20 s ...`), then the click arrives. Runtime 155
  delivers it at once. Next step: the window thread could wake itself on
  input (outside this track's files: compat/hwui/window).
- Observed: on windows-2025 the OS denies geolocation (the page gets error 1
  after the app granted it); on windows-2022 it times out (error 3). Runtime
  131 keeps `window.opener` in the new window but the opener gets no
  `postMessage` from it and `window.close` raises no `WindowCloseRequested`
  (the test reports it as INFO there; runtime 155 does both). WebView2 counts
  `evaluateJavascript` as a user gesture (`onCreateWindow`'s
  `isUserGesture` is true for a script-opened window).
- The Find API exists on both runtimes' paths: `ICoreWebView2Find` where
  `ICoreWebView2_28` is there, `PageScripts.find` otherwise (`find: match 0
  of 4`, `match 1 of 4` on both).

### web3 track (ADR 0058)

- androidx.webkit: Gesher's support library glue (`SupportLib`, `org.chromium.support_lib_glue.SupportLibReflectionUtil`):
  WebMessageListener (main frames, strings and ArrayBuffer payloads), document-start scripts, ProxyController (applies
  to the process's WebView2 environment when set before it starts), multi-process query and
  the framework-backed features. Test: web3app.apk (androidx.webkit 1.18.0 from Maven) in
  54-web3.ps1.
- navigator.geolocation from LocationManager (`GeolocationShim`), the WebView's
  AccessibilityNodeProvider from WebView2's UI Automation tree (`WebViewAccessibility`), and
  WebView2's tree under the WebView's element for UI Automation clients (docs/services.md).
- Status and CI runs: see "Status and next steps (web3)" below.

### In progress

- web3 full-stage verification after correcting the completed geocoder probe
  process lifetime; all 14 web3 scenarios already pass on both runners in
  ci 40345505558. See the current gate below.

### Not done / limits

- Shapes ignore the views' scale and rotation; partly transparent views over
  a WebView show the app's surface; a view drawn over the WebView by a
  parent's `onDrawForeground`/`dispatchDraw` (not a child view) is not
  found.
- Page-to-app port messages cannot transfer additional ports. Typed `ArrayBuffer`
  support through `WebViewCompat`, listeners, reply proxies and ports is implemented
  with runtime scenario proof in ci 40345505558; framework `WebMessage` remains its Android string API.
- Client certificates: only certificates in Windows' store can be sent;
  `proceed()` with any other key goes on without one. Tested: the request
  callback and `ignore()`.
- `onSafeBrowsingHit` is never called (SmartScreen has no callback).
- Accessibility: Android page nodes and the external UIA tree are implemented;
  external actions pass on both runtimes in ci 40345505558. The full-stage
  gate is recorded below.
- `capturePicture` is what is shown, not the whole page; text zoom does not
  reach cross-origin iframes or closed shadow roots; multi-step
  `goBackOrForward` may ask `shouldOverrideUrlLoading`.
- Typical apps open their chooser with `FileChooserParams.createIntent()`
  (ACTION_GET_CONTENT): Gesher has no document picker Activity for it yet;
  apps that return false get the Windows dialog.

### Status and next steps (web3)

For final coherent proof, this prepared Web3 source is merged into the owned
Windows4 candidate rather than dispatched again unchanged. That candidate
also includes verified integration30deb08c/exit freshness, ready Exec4test74,
verified Media4formatc5962291 and only the scoped-verified Net4 cache helper.
One fresh full source must prove all14Web3 checks, all wrapper/child exits and
the Windows4/other scoped tests together, plus actual package and both ten-app
e2e suites. The earlier strict4f25387 result below remains separate evidence;
it is not retroactively upgraded to fresh-exit or combined-source acceptance.

Prepared source now includes coordinator integration
f17d03b1a96f4f0f62ad1d1101ec1eb01b93873d (merge079e0d4b). Root personally
verified Media3/live-environ/deterministic-TLS full40448521754/dd06d296 and
the merged non-doc tree matches that source. The Services merge preserves
Web3 service changes and adds MediaSession registration; all five network
test hashes remain identical. A fresh full run still requires the corrected
exit-freshness prerequisite and both complete ten-app e2e suites, including
Just Player/Puzzles/TIC80. No new CI is dispatched by this preparation merge.

Strict-exit full CI **40449137605** completes green at exact
`4f253878331b4662abe044fa71127b87b881fd1a`. Commit5d802f5 adds only the
PowerShell exit checks and successful lifecycle output described below; app
assertions, runtime and deadlines are unchanged. Actual main122007461704
has203ABI boundaries/zero problems, framework122007511312 has javac zero
errors and the app/graphics/Web3 builds, package122009867000 has installed
oatdump/runtime/window/input/uninstall cleanup, and both e2e logs122010490181
and122010490086 have all nine apps including Puzzles/TIC80, four transport
cases, association/shortcut and zero unexpected failures. All28 jobs succeed
or skip (22/6). Both actual Windows logs122009867037/122009867019 end with
zero failed tests, all14Web3 PASS and no raw top-level FAIL. Each has five
single-process VM0 results, six device-launcher0 results and six child-zero
markers. Both A11y modes return from onDestroy and finish native-window/input/
surface teardown. Original startup gates pass (JIT414/432 and479/506 ms).
The child markers still require the freshness prerequisite below; this green
run is not final proof of that property. Watch:
C:/work/gesher-ci-review/web3-40449137605-watch.log.

A separate backing-cache freshness prerequisite remains open: processDied
removes a ProcessRecord before its asynchronous OS-exit poll publishes the
package's last exit, and a later start does not clear that cached result.
A fresh launcher log can therefore contain an earlier process generation's
zero. The coordinator owns generation-aware clearing/publication, PID/start
sequence race controls, unknown-exit failure and actual launcher checks in
the exec4-exit slice. This agent will not edit those process-exit fields or
methods. Preserve the strict run unchanged, but do not accept its child-zero
marker as fresh OS-exit proof until that prerequisite is verified. This is
not a claim about the cause of the earlier UIA teardown stall.

The next source imports the reviewed positive HTTP/SNI test slice from Media3
836482975254ec3fbcbbdb190398d65dc79fae11 (patch SHA256
ae93ceeed2954f7795bdc052383b8a2be9277696236ea6441904b9b016e89689).
All five resulting network test files match the combined audit's exact hashes;
the negative-certificate and NetApp files already matched. This agent read
the actual network scope in both Media40448521754/dd06d296 logs122008646975/
122008646925: dedicated HTTP200, two names/distinct certificates on a separate
SNI listener, exact missing/unknown-name hostname rejections, all four
certificate causes, public Google checks, both NetApp modes and cleanup pass.
The scope is tested through real HttpsURLConnection/Conscrypt and preserves
the original public DNS/HTTPS204/TLS1.3/SNI/hostname blocks. It changes no
production trust or timeout. This imported source still needs a new combined
Web3 full run with the corrected process-exit prerequisite and latest verified
integration. Strict4f25387 above remains evidence for its original frozen source.

Completed full diagnostic **40444053066** uses exact
`cbf56399203dbdc2729f20a40b8ff69b821145a6`, with the lifecycle/window/log-tail
instrumentation below and coordinator-verified native clock/width integration
8922a3e. Those runtime changes are not claimed as the cause of the prior
teardown failure. Actual main121990960481 confirms patch0573, width/clock
fixture builds and203ABI/zero problems. Framework121991012602 confirms javac
zero errors and the new app/graphics/web3 APK. Package121993855040 confirms
installed oatdump/runtime/window/input/uninstall cleanup. Both actual e2e
logs121994560872/121994560985 have nine apps including Puzzles/TIC80, four
transport cases, association/shortcut and zero unexpected failures each.
Both actual Windows logs121996193503/121996193480 have all14Web3 and
every-check-passed markers; every job succeeds/skips (22/6) and the original
startup gates pass (JIT352/387 and391/423 ms). This is completed evidence
for that source combination, not attribution of the previous teardown cause.
Watch: C:/work/gesher-ci-review/web3-40444053066-watch.log, interval120.

Final source review found a termination-oracle gap: Web3Run checked deadlines
and app assertions but not the wrapper exit code or the device launcher's
actual child exit-code marker. A crash after done could therefore pass. The
strict source additionally requires both exit codes to be zero and prints the
actual lifecycle/child-completion lines even on success. Runtime, app assertions
and deadlines remain unchanged. A fresh full source with that stronger oracle
has now passed as40449137605, but its backing-cache prerequisite above remains
required before the final Web3 handoff. The earlier green source is retained
without claiming unprinted normal-exit evidence or the prior stall's cause.

Completed changed-source full CI **40432795403** uses exact
`2755f218b41f3e4c474d3151ce66a2f005d3aa8a`. It merges current integration
9dd57f5 (documentation-only after coordinator tip 42cc1c0), including verified
startup profile merge 2ba9a11. The coordinator personally read profile source
ca46e99/run 40414859801 (18 AOT checks per runner and original gates) and combined
integration run 40416300047 before authorizing this one fresh Web3 run with
the changed verified profile input. The original thresholds remain unchanged.
Watch: C:/work/gesher-ci-review/web3-40432795403-watch.log, interval 120.
All C/C++/Java compilation and native/JVM fixtures remain CI-only.
It is COMPLETE RED: 28 jobs, 21 success, six skipped and one failed Windows
job. Both actual Windows logs have been read; no full-stage acceptance follows.

The current main build succeeds in 40m21 and its actual ABI check reports
203 boundaries/zero problems. Framework job 121955313869 was read: javac
zero errors and actual AndroidX WebKit 1.18.0 web3app build. Package job
121967311150 succeeds in 2m1; the actual log confirms installed oatdump/boot/
runtime, app HWND/input/resize and full uninstall cleanup. Windows jobs
121967311074 (2022) ends with zero failed tests/all 14 Web3 checks. Windows
2025 job 121967311081 has three failures: device A11yActivity completes every
UIA/app assertion, including Chromium's button/DOM pressed2 and app done, but
the process fails to exit after 60+60 seconds and WM_CLOSE and is killed.
The two following NetActivity device launches then time out with no app
markers. This is a real teardown/device-continuation failure. Both original
boot gates now pass (JIT medians 414/439 ms on 2022 and 473/508 on 2025).
All four local certificate rejection causes, real positive internet checks
and complete TLS cleanup pass on both. Both actual e2e logs are read:
121967975250 (2022) and 121967975130 (2025) pass all nine apps including
Puzzles/TIC-80, four pinned-byte transport fixtures, APK association and Start
menu shortcut, with zero unexpected failures each. Complete actual Windows
results from a corrected full source remain required for acceptance.

The next diagnostic source preserves every existing assertion and deadline.
It prints the actual failure-log tail and bounded process/thread states after
the existing exit deadline has already failed. Fixture lifecycle and window
teardown phase markers identify the last completed operation. A late exit
cannot turn that failure into PASS. No teardown fix is claimed from this
instrumentation. Java UiaBridge.raise already queues through sEvents before
native UIA calls; an initial hypothesis of an immediate COM outcall under
the original caller's framework lock was rejected before any code change.

Completed full ci **40376044459** at
`939ec313d0fe5a2d8410ee700a927fad0538269e`, with AOT3 foundation f5ce6f6
and bounded TLS fixture cleanup. All 14 web3 checks pass per runner; the new
TLS fixture and every root/negative/app cleanup marker complete on both.
Windows 2025 ends with zero failed tests; Windows 2022 has one AOT2 JIT
startup threshold failure (profile/speed medians 452/404 ms; interpreter
571/612 ms). Package actual cleanup and both nine-app e2e jobs pass, including
required TIC-80/Puzzles, four pinned-byte transport cases and zero unexpected
failures. Every other job is success/skipped. The sole startup failure is not
waived; the coordinator owns its diagnosis before another full combined run.
Watch/logs: `C:/work/gesher-ci-review/web3-40376044459-watch.log` and
`web3-40376044459-win2022.log` / `-win2025.log`. No merge gate is closed.

Completed diagnostic ci **40364697280**, exact source
`eee306b12a958286b72da8b30071438a9f1acdf3`; watch output:
`C:/work/gesher-ci-review/web3-40364697280-successor-watch.log`. All 14 web3
checks pass on both runners. Windows 2022 ends with `0 test(s) failed`;
package actual cleanup and both nine-app e2e jobs pass with required
TIC-80/Puzzles and zero unexpected failures. Windows 2025 reaches its
60-minute limit without a final zero-failure summary. Its last PASS is
56-net's complete internet/TLS/negative-certificate group at 17:26:36 UTC;
the log is silent until cancellation at 18:08:55. This run is not mergeable.

Current work merges verified AOT3 foundation f5ce6f6 and replaces the local
TLS test servers' unbounded ThreadJob teardown with owned accepted sockets,
cancellable handshakes/reads and bounded joins. An own Windows fixture passes
idle accept, incomplete TLS handshake and accepted idle HTTP-read cleanup.
Precise before/after cleanup markers distinguish server stop, ROOT-store
removal and certificate disposal in the next CI. The old log identifies the
cleanup interval, not which exact call blocked; no runtime assertion is waived.
No full-stage milestone is closed before a complete new Windows/package/e2e
run on this combined source.

Next combined CI is ready with verified native3 foundation f677944f merged,
native geocoder exit 1f1cc96, and exec3's source-only Launcher framing fixes
8eac61c/d2a5f7b. The native3 merge retained the newer native probe exit when
resolving its older geocoder helper. The forwarding regression passes locally
for partial UTF-8 titles, concurrent complete lines, log truncation and final
fragments; exec.yml now checks out its helper and runs that JDK regression.
Window/frame/action assertions remain unchanged. Full CI still must pass.

Full-stage gate awaits the next combined run. Completed **ci 40353139413**
at `6270c9e84e0a8f3486a77824ecb113c563d2871d` again passes all 14 web3
checks per runner, package and both e2e jobs. Windows 2022 fails only the
completed geocoder probe's CLR teardown; Windows 2025 has the same failure
and a windows3 launcher-log framing failure. These remain failed checks.
Fix 1f1cc96 uses Win32 TerminateProcess on the isolated current probe only
after its real answer is flushed (errors exit one; both guards remain).
Own-byte child fixtures verify output and exit codes zero/one. exec3 owns
the Launcher fix: an actual first-frame line was split by the launcher's own
startActivityAndWait message while forwarding partial child-log chunks.
Wait for its minimal patch before the next full web3 CI. No new roadmap
milestone is closed before complete Windows/package/e2e success.

Earlier completed run **40345505558 at 2130071** also has all **14 web3
checks passing on each runner** (`INFO  web3: every check passed`):

- androidx.webkit 1.18.0 from Maven: feature discovery, proxy override before
  the first WebView, origin-aware listener/replies, document-start scripts
  and removal, Safe Browsing setting and main-frame messages.
- `WEB_MESSAGE_ARRAY_BUFFER`: a 70,000-byte pattern reaches listeners and
  message ports intact; replies, empty buffers and app-to-page port data
  retain binary types. Both process modes pass on both runners.
- Geolocation from LocationManager test providers: getCurrentPosition,
  watchPosition, permission prompt and disabled-setting error, in single
  process and device app processes on both runners.
- The Android page provider finds a heading/button/edit field and changes
  DOM state. External UIA invokes an Android button, sets text, toggles a
  checkbox, finds Chrome's subtree and invokes the web button. The Activity
  stays alive until the DOM confirms `pressed 2`; assertions retain the
  exact names, roles and action results on WebView2 131 and 155.
- Selected-interface sockets, source addresses, DNS, HTTP and process binding;
  all seven assigned libandroid networking calls from real x86_64 and
  translated arm64 ELF libraries, in both process modes. See network.md.

40345505558 also passes package install/run/input/uninstall cleanup and both
e2e jobs: all nine apps, required TIC-80, four pinned-byte APK transport
fixtures and `0 unexpected failures` each. Windows 2025 has zero failed
tests. Windows 2022 has one failure outside web3: the geocoder probe printed
the completed `InvalidCredentials` result but did not exit before its
45-second guard. That timeout is a failure. Fix 58d7dc6 flushes the genuine
awaited result, then exits zero; errors/inner timeouts exit one. Both the
30-second wait and the outer 45-second guard remain. Environment.Exit itself still hung in 40353139413, so the native exit fix
above now awaits CI; a local no-answer probe still failed the outer guard.

Remaining WebView contracts belong to **web4 / ADR 0072**: subframe support
for listeners/scripts/geolocation, additional page-to-app port transfers,
late ProxyController environment replacement and reverse bypass, client
certificate keys outside Windows, Safe Browsing callbacks, geometry/zoom/
capture limits and the missing document-picker flow. These remain open;
current scenario proof does not establish complete Android WebView behavior.
Network/socket/resolver/hardware gaps belong to **net4 / ADR 0070** and are
listed in network.md and its central handoff brief. Actual Narrator speech,
real Wi-Fi/VPN hardware and captive-portal transitions are not CI claims.

Earlier diagnostics explain the retained implementation choices:

- 40309961504 / 40318144247 exposed hosted-HWND provider cycles. A real host
  node uses `HOST_VIEW_ID=-1`, and a hosted override needs
  `ProviderOptions_OverrideProvider`. An own native provider fixture without
  ART or WebView2 reproduced the loop and verified that flag's effect.
- 40325234847 exposed fixture all-caps, old Chromium's missing HeadingLevel
  and the relative NDK load path. Exact button text, the semantic ARIA heading
  fallback and absolute paths correct those cases.
- 40338521188 exposed premature Activity completion and device-server
  environment inheritance. External web invocation/DOM feedback now controls
  completion; an Intent extra selects the device's arm64 library.
- 40333695614 was superseded after builds/media succeeded; it has no complete
  runtime result. A slow media preparation step is not a runtime failure or
  an assumed known flake.

Shared/additive edits: framework.yml's test app build, native-libs.yml's two
NDK builds, conscrypt.cmake's network/proxy objects and oleaut32 link,
webview.cmake's UIA client object, app bootstrap accessibility/proxy hooks,
docs/services.md, and approved POSIX/bionic networking files listed in
network.md. The coordinator reliability patch adds ci.yml's pinned APK cache,
tests/e2e transport helpers/fixtures and the bounded 58-devices geocoder probe.
The shared PrintWindow capture fix was imported from the coordinator and is
already in verified aot2 integration.

Pitfalls: detach threads attached to ART before exit; enable accessibility
for screen-reader state rather than every ambient UIA client; restore the
runner's proxy settings after tests; preserve byte pins across cache/mirrors.
Use job logs, not artifact downloads, for review. Local checks are limited to
source inspection and lightweight script parsing; C/C++ compilation and
native fixture execution run only in CI.

Recovery update (2026-10-27): current integration a0f32e1 (including verified
AOT runtime merge 6dc3f03) is merged into the Web3 preparation branch. The
coordinator's new native CI-only rule applies to every C/C++ fixture as well;
there will be no local native compilation or execution. Web3's latest own
full diagnostic remains 40376044459 at 939ec313d0fe5a2d8410ee700a927fad0538269e:
all 14 Web3 checks pass on both runners, with package and both e2e jobs green;
Windows 2022's boot performance failure still prevents full-stage acceptance.
The earlier hold for coordinator startup diagnosis ended only after its
verified profile input merged; current run40432795403 above is the single
authorized changed-source validation. A final source must include the latest
verified integration.
The separate Windows4/native evidence does not establish Web3 or release
completion. No roadmap item or release gate is closed by this merge.

Worker startup sends `Runtime.runIfWaitingForDebugger` on the exact registered
extension-worker session before `Runtime.enable`, without waiting for enable's
reply. A newly discovered worker may still be waiting for debugger startup;
resuming it does not establish the authenticated binding or answer an app's
credential prompt. The same context-origin, session, binding, epoch and consent
checks and the original ten-second handshake deadline still apply.
Protocol contract: https://chromedevtools.github.io/devtools-protocol/tot/Runtime/#method-runIfWaitingForDebugger.

The native WebView thread establishes Gesher's existing per-monitor-v2 process
DPI policy before creating its parking window or the first controller. Android
may create its first Win32 Activity window later; that class initialization
must not change the process DPI default underneath live WebView2 windows.
A manifest or earlier caller's established DPI policy remains authoritative.
Windows rejects incompatible in-process window parenting with
[`ERROR_INVALID_STATE`](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setparent).
The real Windows two-controller context fixture covers the late initialization
order; installed Windowing still requires the complete Java handshake and UI.
