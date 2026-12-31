# Persisted logs and credential redaction

On Android, logcat is an in-memory ring buffer in `logd`. An application reads
only its own records, and other records need the privileged `READ_LOGS`
permission ([Logcat](https://developer.android.com/tools/logcat),
[`READ_LOGS`](https://developer.android.com/reference/android/Manifest.permission#READ_LOGS)).
The buffer does not survive a reboot. An app process's stdout and stderr go to
logcat (`System.out`/`System.err`) or to `/dev/null`.

Gesher has no `logd`. It keeps each process's log in files in the profile's
logs directory (`%LOCALAPPDATA%\Gesher\logs` by default, `$GESHER_LOGS` to
override; see `Device.logsDir`):

| File | Written by |
| --- | --- |
| `<package>.log.logcat` | Binary `GOLG` record stream (`GESHER_LOG_FILE`, `compat/posix/src/logging.cc`). `logcat` reads it. |
| `<package>.log` | The app process's stdout and stderr: liblog's stderr echo (Java `Log`, host liblog's forwarded logger, the guest `__android_log_*` in `compat/bionic/stdio_bionic.cc`) and `System.out`/`System.err`. |
| `system_server.log`, `binderd.log`, `servicemanager.log` | The device's own processes' stdout and stderr. |
| `<package>.crash.log` | App crash notice reports (`CrashReport`, [app-crash-notices.md](app-crash-notices.md)). |

These files last longer than logcat and are easier to collect: backups,
support requests and the Control Center's "Open logs location" all reach them.
Applications and libraries log credentials at debug level because they expect
logcat's limits. microG, for example, logs Google OAuth access tokens
(`getAuthToken: ya29.…`) and the GCM `auth_token`. Gesher therefore replaces
credential values with `<redacted>` **before** they are written to any of these
files. This applies to every package and every priority.

## What is redacted

Values are replaced and the surrounding text is kept, so the log stays useful:

- Google token formats, wherever they appear: `ya29.` access tokens,
  `aas_et/` master tokens, `oauth2_4/` codes, and `1//` refresh tokens (at least
  20 token characters, and not after a letter or digit, because `1//` also
  appears in ordinary text). The prefix is kept (`ya29.<redacted>`).
- `Bearer <token>`.
- `key=value`, `key: value`, `"key": "value"` and `key='value'` whose key ends
  with `token`, `secret`, `password`, `passwd` or `cookie`, or is
  `authorization`, `auth`, `apikey` or `api_key`, ignoring case. This covers
  `auth_token`, `authToken`, `securityToken`, `access_token`, `refresh_token`,
  `id_token`, `Token`, `client_secret`, `Passwd`, `Cookie`, `Set-Cookie` and
  `Authorization`. An unquoted value ends at whitespace or at one of
  `, ; & ) } ] " '`. A quoted value ends at its closing quote, not at an
  escaped one (`\"`). The same forms inside an escaped JSON string
  (`{\"access_token\":\"…\"}`, a JSON body logged as a string) are
  recognized too. A value of `true`, `false` or `null` is a state, not a
  credential, and is kept (`setCookie: true`). A bare `auth:` is a common
  message prefix, so `auth` is a credential key only with `=` or as a quoted
  key (`auth=…`, `"auth": "…"`). `Authorization`
  and `…cookie` header values run to the end of the line (`Bearer x`,
  `a=1; b=2`).

Matching uses ASCII only. Other bytes, such as UTF-8 text, pass through
unchanged, and a value is never cut inside a multi-byte character. Redacting
text that is already redacted changes nothing.

## Where it happens

The rules are implemented twice, with the same tests
(`tests/logging/redaction_vectors.inc`):

- Native: `gesher::logging::RedactCredentials`. `Record` applies it before
  framing a `GOLG` record, so the length fields describe the redacted text. A
  message that grows past the 4096-byte field is cut at the field's limit, as
  any long message is. The host liblog logger
  (`compat/posix/src/android_log_write.cc`) gives the forwarded stderr logger
  the redacted message. The guest liblog (`LogWrite` in
  `compat/bionic/stdio_bionic.cc`) redacts before both sinks. The format
  arguments of `__android_log_print` are joined before redaction, so a token
  split across them is still found. Scanning is one pass with no regular
  expressions. A message with no credential allocates nothing, and the
  record's lock-free fast path is unchanged.
- Java: `com.gesher.app.LogRedaction`. `GesherAppProcess`, `Main` and
  `SystemServer` install it on `System.out`/`System.err` at startup. It
  redacts each line before writing it. A complete line is written at once. A
  partial line waits for its newline, an explicit flush, exit or 8 KiB, so
  `print("ya2"); print("9.…")` is still recognized. `CrashReport` redacts the
  stack trace text.

Records are redacted when they are written, so `logcat` (Gesher's reader of
the persisted buffer) shows the redacted text, including to the app that
logged it. Log APIs, tags, priorities, loggability properties and record
framing are unchanged.

## Logs from earlier versions

When the device starts, `Launcher` rewrites the logs directory once, before any
of the device's processes run (`LogRedaction.scrubLogs`):

- Text logs are streamed through the same redaction into a temporary file. The
  temporary file replaces the log only when something changed.
- A `.logcat` file is rewritten record by record with corrected lengths. A
  broken tail (a writer killed during an append) is dropped and the records
  before it are kept, so `logcat` can read them again. A file that does not
  start with a valid record is deleted, because it cannot be redacted and
  `logcat` cannot read it anyway. Leftover `.redacting` temporary files from an
  interrupted pass are removed.

The marker file `.credentials-redacted-v1` records the pass. If a file cannot
be replaced (for example, another program holds it open without delete
sharing), the marker is not written and the pass runs again at the next start.
Gesher's own processes hold a package's `.log` with delete sharing, so a
process left from an older device does not block the replacement; its later
output goes to the replaced file and is not kept. The pass scans every log
once (a few hundred MB/s on a JIT), so a profile with very large `.log` files
starts the first device more slowly once.

## Limits

- Bytes a process writes straight to its stdout/stderr descriptors from
  native code (`write(2, …)`, `printf`), other than through liblog or Java's
  `System.out`/`System.err`, are not filtered.
- Credentials in formats other than those above are not recognized. Examples
  are an unlabeled opaque session ID and a key name that is not on the list
  (`X-Goog-Api-Key`).
- A credential split by an explicit flush in the middle of a Java line, by
  the 8 KiB bound of a Java line without a newline, or by a native stderr
  write in the middle of one, is redacted only in the part that still
  matches.

## Protected runtime diagnostics (0.4 and later)

The installed protected runtime writes active logs under
`%ProgramData%\Gesher Protected Android\<desktop SID>\desktop-<profile hash>\logs`.
The profile hash is SHA256 of the native launcher's normalized profile encoded as
UTF-16LE (the default profile hashes the empty string). Broker lifecycle records
`protected-startup.log` and `protected-installation.log` are in the installed
`Gesher Raw USB Broker` directory. When the system server ends before the
device is ready, the startup record carries its own exit code when available
(`system_server_exit=0x...`). The existing `broker_exit=0x...` field records a
broker exit detected during the Binder-authority handshake. These codes may be
an NTSTATUS such as `0xc0000135` when Windows could not start the process, or the
status the guest exited with. They are the first clue when the process ended
before writing its log. Failure to query an exit code does not change the
startup failure's original status or stage.
The old profile logs still contain Control
Center diagnostics and pre-migration history, but are not the active device logs.

The Control Center's **Open logs location** resolves the current native location
without booting the device. For the protected runtime, it displays the actual
path and offers full diagnostics export, including when that folder is already
readable. Explorer selects the resulting desktop-owned ZIP instead of browsing
the protected directory; this avoids Explorer's permission-changing **Continue**
flow. Legacy desktop-owned log folders remain directly browsable. Explorer is
not elevated and protected ACLs are not changed.

**Export diagnostics…**, also available in error dialogs, requests UAC for
protected collection and saves a ZIP selected by the desktop user. The authority
authenticates the original desktop session, including when a different admin
supplies UAC credentials. It collects broker lifecycle records and every regular
file in the active runtime log directory, independently of realm creation,
migration and boot. It opens destination files under the desktop token, rejects
reparse points and hard-linked source logs, and does not change source data.
The unelevated helper adds the desktop profile's logs. Live files are copied to
their initial length; subsequent appends belong to a later collection.

While the export runs, from the file choice to its end, a window in the
Control Center's language says that diagnostics are being collected, that
Windows may ask for administrator approval, and that if no approval window
appears the shield flashing in the taskbar opens it (Windows can start the
prompt minimized, since the request comes from a background process). The
window is in the taskbar, is not kept on top of other windows, and cannot be
closed before the export ends. Collection starts once the window is shown,
and the window does not take the focus back from an approval prompt;
collection runs on a background thread, so it keeps responding. If the
window cannot be shown, the reason is written to the Control Center log and
the export runs without it. When the export ends it closes, after any
message (one that cannot come up over the window is shown once it has
closed): a partial archive keeps its warning, a failure its error, and a
declined or cancelled approval (`ERROR_CANCELLED`, 1223, from the elevation
request) says that the approval was cancelled and no file was created. A
complete export shows no message; Explorer selects the ZIP. The window
changes neither what is collected nor where it is written.

### Startup drive diagnostics

A failure at `data.documents-drive.original-drive-required` with `win32=15`
means saved drive-relative document grants need their original Windows drive
before the first private import. Follow [Importing saved document grants](sandbox.md#importing-saved-document-grants);
do not guess a drive or delete grants. `data.documents-drive.launcher-drive`
with the same code instead means the launcher's drive could not be established.
The remaining `data.documents-drive.*` stages distinguish reading the immutable
binding, locating the source, scanning grants, consent and writing the binding.
They contain no file paths, user identities or saved URIs. Older builds reported
all these operations under `data.desktop-token-user`; that older stage alone
does not identify which one failed.

### Startup timing

`system_server.log` interleaves two kinds of line. Records written through
liblog's stderr echo (`android.util.Log`, ART and other native logging) start
with a timestamp. The system server's own `system_server:` lines
(`SystemServer.log`, written straight to `System.out`) do not, in the portable
and the protected runtime alike. So startup phases that can take seconds log
their own elapsed milliseconds (`StartupTiming`), which do not depend on the
lines around them:

```
system_server: startup timing: data-recovery elapsed_ms=12
system_server: startup timing: install-restore com.example elapsed_ms=2400
protected authority: install-restore com.example total_ms=2410 refresh_ms=812 grants_ms=1540 revoked_entries=5321 data_mode=private
system_server: startup timing: install-restore elapsed_ms=13950 packages=14 slow=3
system_server: startup timing: storage-sync elapsed_ms=80
```

On a protected device, `data-recovery` is `PrivateDataActions.recover` and
`install-restore` is the restore of every installation with the protected
authority, one per package, at each start. A restore that takes 250 ms or more
is logged with its package, and the authority appends its own record for it:
the whole restore (`total_ms`), the refresh of the private data identities
(`refresh_ms`), the desktop user's grants on the package's data (`grants_ms`;
for a private package these are revoked object by object, `revoked_entries`
objects), and the package's data mode (`private`, `desktop`, `deferred` for a
pending isolation transition, or `none`). `storage-sync` is
`ExternalStorageAccess.syncAll`, in every mode. The lines hold only fixed
words, numbers and a package name, so filtered export keeps them whole.

### Filtered export from the Control Center

The **Export diagnostics…** button, protected-folder export offer and error-dialog
export all ask which archive to create. **Yes** selects personal-detail filtering
(the default); **No** explicitly selects a full archive for private support;
**Cancel** creates nothing. Full export can contain personal information. The
native `export-logs` CLI remains a full collection operation.

Filtering runs on collected copies, never the active logs. The ZIP includes only
the filtered output directory. Original names become `log-NNNN.txt`, and original
collection reports and `root-security.txt` are replaced by a fixed-label
`collection.txt` with collection status and inclusion, omission and cut-short
counts. From the protected collection it keeps only fixed facts:
`Protected collection: not run`
when `gesher-app.exe` is absent, otherwise the numeric
`Protected collection exit code` of `gesher-app export-logs` (1060 when the
protected runtime service is not installed on the PC, as on a PC where a portable
copy was only extracted, or updated from a release before 0.4.0) and `Protected report: present` or `missing`. No path,
name or message from either original report is carried over. Binary
logcat and unknown formats are omitted; the process text logs carry the mirrored
messages. Full export retains the originals when that extra evidence is needed.

Cookies, tokens, passwords and other credentials are removed whatever service
they belong to:

- HTTP headers anywhere in a line (`Cookie`, `Set-Cookie`, `Cookie2`,
  `Set-Cookie2`, `Authorization` and `Proxy-Authorization` with any scheme,
  `WWW-Authenticate`, `X-Api-Key`, `X-Auth-Token`, `X-Goog-*` credential
  headers, `X-Firebase-AppCheck`, `X-Hub-Signature` and any `*-Token`,
  `*-Secret` or `X-*-Key` header), and cookie lists right after the word
  `cookie` (`cookie a=1; b=2`). A line such as `cookie policy=strict` stays.
- Credential fields in `name=value`, `name: value`, JSON and `--name value`
  form (and the JSON members `"pin"` and `"pass"`): tokens, secrets, passwords (`pwd`, `passphrase`), credentials, API,
  access, account and private keys (also plural: `keys`, `api_keys`), access signatures (`access_signature`,
  `SharedAccessSignature`), `auth` and `authorization` fields, `sessionid` and
  `session_id` fields, and session cookies (`SID`, `HSID`, `APISID`, `LSID`, `NID`,
  `SESSION`, `__Secure-*`, `__Host-*`, `PHPSESSID`, `JSESSIONID`,
  `ASPSESSIONID*`, `connect.sid`, `*_session`, `ESTSAUTHPERSISTENT`,
  `cf_clearance`, `__cf_bm` and the like). A field whose value only says
  whether a credential is set (`true`, `false`, `null`, `none`, an empty
  string) stays, as do counts after plural names (`tokens=5`,
  `max_tokens=4096`, `cookies: 4`), a bare plural ending its line (when the
  next line is not indented and is not a `- ` list item), names such
  as `resId`, `SESSION_STATE` or `cache-key`, and a `SID` field whose value is
  a Windows SID. `signature=valid` and other plain `signature` fields stay.
- Command-line credentials: PowerShell and other single-dash parameters
  (`-Password`, `-Token`, `-ApiKey`, `-Credential`, `-pass`), secure strings
  built with `ConvertTo-SecureString`, and `user:password` after curl's `-u`,
  `-U`, `--user` or `--proxy-user`. `-u` counts only on curl command lines,
  including the lines a curl command continues on after a trailing `\`, `` ` ``
  or `^`, so `docker run -u 1000:1000` and `-update:check` stay.
- XML credential elements and entries with their text (`<Password>`, `<pass>`,
  `<entry key="password">`, Android preferences such as
  `<string name="auth_token">`, `<add key="ApiKey" value="...">`). A `<` right
  after a name is a generic type or a compiler-generated member and stays
  (`Optional<AccessToken>`, `TokenService.<RefreshToken>d__5.MoveNext()`,
  `<GetToken>d__5.MoveNext()`). A placeholder ends its value (`--token
  <token>`, `Authorization: Bearer <token>`, `unexpected element <Password>`).
- Logcat headers stay: in threadtime (`1234  5678 E Auth    : `) and brief
  (`W/Auth: `, `E/Auth( 1234): `) records the tag names the component that
  logs, so tags such as `Auth` and `GmsAuth` are kept and only the message is
  filtered. A tag named after another credential or personal detail
  (`Token`, `Password`, `Account`) is removed with its message.
- Credential query parameters and fragments (`access_token`, `id_token`, OAuth
  `code` unless it is a number, `sig`, `X-Amz-Signature`, `key` and the like),
  user names and passwords in URLs, and private key blocks up to their end
  marker, across lines.
- Credential formats wherever they appear: JWTs, Google OAuth access, refresh,
  master and authorization-code tokens, Google API keys and OAuth client
  secrets, GitHub, GitLab, Slack, Stripe, Hugging Face, npm and SendGrid
  tokens, `sk-` style API keys, Stripe webhook secrets, AWS access key IDs,
  FCM registration tokens with their instance ID, Microsoft account tokens
  and Android account-manager tokens.
- Base64/base64url runs of 64 characters or more, and shorter runs whose
  decoded text contains a credential marker: `ya29.`, `1//`, `4/0`, `eyJ`,
  `aas_et/`, `oauth2_4/`, `oauth2rt_`, `APA91b`, `AIza`, `GOCSPX-`, `ghp_`-style,
  `github_pat_`, `glpat-`, `xox`, `xapp-`, `sk_`/`rk_` live and test keys,
  `sk-`, `whsec_`, `hf_`, `npm_`, `SG.`, `AKIA`, `ASIA`, `EwA`-`EwD`, `M.C`,
  `M.R`, `Bearer `, `Basic `, `SID=`, a private key marker, or the words
  token, secret, password, cookie or Authorization.

Other known patterns cover account protocol records, local Windows
user/computer/domain names, absolute paths, common relative Windows paths,
URLs, email addresses, phone/long decimal numbers, user SIDs and
network/device identifiers. Common percent and Unicode escapes are decoded
before matching. Path-bearing and sensitive-field tails may
be dropped to avoid guessing the end of an unquoted value. Stack frames,
exception class names, standard leading timestamps and Windows error codes are
preserved where they do not contain a matching personal detail.

Text is processed as strict UTF-8 with bounded lines and regex timeouts. A file
that is not UTF-8 text, holds an ASCII control character other than tab and
carriage return, has a line of more than 64 Ki characters, or makes a rule
that runs time out is omitted whole, with a visibly partial result. The text
checks hold wherever in the file the problem is, also after a cut point
described below; after a cut, only the checks for a credential element's end
tag still run on the rest of the file.

A credential or personal value whose end the filter cannot tell cuts its file
short (issue #986). The lines before the first such value are kept, filtered
as usual, and one line, `[rest of file removed by the diagnostics filter]`,
replaces everything from that value to the end of the file, even where the
value seems to close a few lines later; filtered archives are meant to be
posted publicly. Earlier releases omitted the whole file, so an app's runtime
log, with the native crash report at its end, could be missing from the
archive. Values whose end is unclear include a field whose value starts on the
next line (`password:` ending its line, `Authorization: Bearer`, `account64`),
an open quote, `[` or `{`, a quoted value followed by other text, a field on a
line with escaped quotes, a value that ends with a line continuation (`\`, and
on curl command lines also `` ` `` or `^`), a credential value continued on an
indented line or a `- ` list item (a personal detail such as `package name:`
only on an indented line), values listed under a bare plural (`secrets:`,
`api_keys:`, `passwords =`), a credential entry whose start tag or text does
not close on its line (`<setting name="Password">` before its `<value>`, a
preference value that holds a newline), a credential element whose start tag
does not close on its line, and, in a line of XML tags, a credential element
left open at the end of the line (`<Password>` alone, `<Token>first`,
`<packageSourceCredentials>`) unless the next line starts with an end tag.

The cut starts at the first line that may hold part of the value, which can be
before the line that makes it unclear: when a line of XML tags left a
credential element open, the cut starts at that line. In other text an
element open at the end of a line is a placeholder or a message, as in usage
text or an exception, and the file stays unless a later line ends such an
element without starting it (`</Token>`). The lines between were then its
value, so the cut starts at the first line that left such an element open:
when that end tag comes first, and also when another unclear value comes first
and the end tag is on its line or any line after it. The rebuilt
`collection.txt` counts the files cut short, which are among the text files
included, and a file cut short makes the result visibly partial, as an
omitted file does. A filter setup or archive-write failure
never falls back to a full archive. Cancellation leaves an existing destination
untouched. Neither mode uploads anything.

**Filtering is not a guarantee of anonymity.** Arbitrary names, message bodies,
unlabelled identifiers and unrecognized encodings can remain in application
text. Review the resulting files before publishing. The dialog and archive say
this explicitly. For exact local ACL/SID diagnosis, use a full archive privately;
the filtered archive deliberately omits that evidence.

### Full archive collection reports

`collection.txt` records collection time and desktop-side failures;
`protected/collection.tsv` records each protected source and its Win32 result.
Missing, locked or unsupported entries produce a visibly incomplete archive,
with successfully collected files retained. UAC/file-picker cancellation does
not produce an archive. Log data is streamed to files, not through the bounded
CLI reply, so large logs are not truncated to the protocol's 4 MiB limit.

CLI: `gesher-app logs-location` prints the active protected log directory;
`gesher-app export-logs <new-directory>` collects protected logs and a report
into a new desktop-owned directory. Export requires administrator consent and
returns a nonzero status on partial collection; inspect `collection.tsv` and
retain the successful files in that case. Export also writes
`protected/root-security.txt`: a bounded snapshot of the top-level protected
container's attributes and owner/DACL SDDL. It does not collect SACLs or private
application data and does not change any permissions. A failed snapshot is
recorded in `collection.tsv` and makes the export visibly partial.

### Repair an Explorer-added protected-container grant

Opening `C:\ProgramData\Gesher Protected Android` in Explorer and choosing
**Continue** can add an inheritable full-control ACE for the desktop user. The
protected runtime correctly rejects that changed trust boundary, reporting
a `data.protected-parent` stage with `win32=5`. New diagnostics distinguish
`data.protected-parent.validate` (directory/owner/DACL trust validation) from
`data.protected-parent.grant` (adding the exact runtime traversal grant). Export
diagnostics rather than opening protected log directories through Explorer.
The same grant on the broker's own installation state (its `installation-state`
folder in `<Program Files>\Gesher Raw USB Broker`, that folder's
`<desktop SID>` folder and that folder's `desktop-<profile hash>` folders) is
reported at `data.installation-state-root`, `data.installation-state-owner` or
`data.installation-state-profile`, with `win32=5` and
`private_directory_reason=ace_desktop_user`. On the desktop user's profile
root (`Gesher Protected Android\<desktop SID>\desktop-<profile hash>`) it is
reported at `data.desktop-private-root.validate`, and on the folders below
that root (`data`, `stage`, `logs`, `tmp` and Android's data roots in
`data`) at `data.protected-directories.validate`, where the record names the
folder with a fixed token just before the reason:
`protected_directory=data`, `stage`, `logs`, `tmp`, `media` (`data\media`),
`media-0` (`data\media\0`), `data-data` (`data\data`), `user_de`
(`data\user_de`) or `user_de-0` (`data\user_de\0`), never a path; the
`data.protected-directories.adopt` and `.grant` steps carry it too. Startup
reports only the first folder it refuses.

#### From the Control Center

When **Start Device** fails with `win32=5` (exit code 5), the error dialog
explains this cause and offers **Repair permissions…**. The Control Center
cannot read the broker's startup record itself (only SYSTEM and Administrators
can), so it offers the action for every start refused access and lets the
helper decide. Choosing it shows a confirmation that names what is removed and
that apps and data are kept; only then is the installed helper started
elevated, and Windows asks for administrator approval. The Control Center passes
the SID of the desktop user it runs as, read before elevation, so an
administrator who approves from another account does not substitute their own.
The helper runs with `-FromStartupRecord`: it reads
`protected-startup.log` in the installed `Gesher Raw USB Broker` directory and
continues only when that record ends with
`private_directory_reason=ace_desktop_user` for `win32=5` at
`data.protected-parent.validate` (the container),
`data.desktop-owner-root.validate` (the desktop user's own
`Gesher Protected Android\<desktop SID>` directory),
`data.desktop-private-root.validate` (that directory's `desktop-<profile hash>`
profile roots), `data.protected-directories.validate` with
`protected_directory=logs` (the `logs` folder in a profile root) or one of the
installation-state stages above. It then removes
that one grant from that directory under the rules below, or changes nothing.
For `data.desktop-private-root.validate` it removes the grant, in one run,
from each of the desktop user's profile roots that carries it (at least one
must); see **Profile roots** below. For `protected_directory=logs` it removes
the grant, in one run, from each of the desktop user's `logs` folders that
carries it (at least one must), and its inherited copies from the log files
directly in them; see **Logs folders** below. For an installation-state
stage it checks the whole installation-state chain of the desktop user it was
given (`installation-state`, its `<desktop SID>` folder and that folder's
`desktop-<profile hash>` folders) and removes the grant, in the same run, from
every folder of the chain that carries it; the folder the record names (for
`data.installation-state-profile`, one of the profile folders) must carry it.
**Continue** also gave every file directly in such a folder that inherits its
permissions an inherited copy of the grant, and the broker reads some of those
files (`documents-drive`, the `revoked.*` markers) by name; removing the
folder's entry does not remove those copies, so the helper removes them from
those files in the same run, before it changes the folders. Gesher creates
those files with default permissions, so a file that carries the inherited
grant must carry nothing else but the entries it inherited for SYSTEM and
Administrators. A file there that the desktop user owns, any other entry for
the desktop user on it (an explicit one, another access mask, a deny), any
other entry on a file that carries the grant (explicit, for another trustee,
a deny included), or, on a file without an entry for the desktop user (such as
the protected journals, which are left as they are), access for anyone other
than SYSTEM, Administrators, OWNER RIGHTS, a service or an AppContainer
package is refused (exit code `11`). So is a folder directly in it that
inherited the grant or that the desktop user owns: Gesher creates its own
folders there (the broker the per-app and migration folders, and the elevated
data-conflict helper `data-conflict-recovery`) with protected permissions,
which Continue does not change, and they are left as they are. A link, or a
file with a second hard link, is refused as a link (exit code `12`). Every
folder of the chain, and every file and folder directly in each folder to
repair (at most 4096 there, or the repair is refused), is checked before the
first change, so a refusal anywhere changes nothing. Until a folder is
repaired, the desktop user can still add or replace entries in it after they
were checked, so after the last change the helper checks the entries
directly in each folder repaired again; if the check before the first change
would now refuse or change one of them (for example because it carries the
grant, belongs to the desktop user, gives access to another trustee or is a
link), or would refuse the folder for holding too many entries, it reports an
unfinished repair (exit code `1`) naming them (the folders are repaired by
then, so a later run does not find them again: export diagnostics).
Windows checks permissions when a file or folder is opened, so a program
that opened one while the grant was there keeps that access until it closes
it; signing out or restarting Windows closes handles opened earlier. The
dialog reports the result: removed, with an offer to start the device again;
administrator approval declined; the record does not show this grant;
different permissions, a link or an unsupported drive (refused, nothing
changed); the record could not be read; or an unfinished repair with its exit
code. Nothing runs automatically and nothing is reset recursively. If another
directory outside that chain carries the grant too, the next start reports it
and the dialog offers the repair again.

**Profile roots.** The broker creates the desktop user's profile root with a
protected DACL of SYSTEM and Administrators, gives the protected runtime and
the device's system server (an AppContainer package) inheritable full control
there, and validates it accepting only those, other AppContainer packages and
OWNER RIGHTS limited to read control. Everything it keeps in that root is a
folder it creates with its own protected DACL (`data`, `stage`, `logs`,
`tmp`, `retired-app-state` and a portable profile's imported or previous
data), and it keeps no file of its own there (only a backup this helper wrote,
`.gesher-root-dacl-*.txt`, stays in a repaired profile root, as in every folder
it repairs). **Continue** on the profile root also gave
an inherited copy of the grant to every entry directly in it that inherits its
permissions, and on to their own entries, but Windows stops that propagation at
a protected folder, so Gesher's folders and the application data below them
did not get it. The helper accepts a profile root owned by SYSTEM or
Administrators (left as it is) with a protected DACL holding SYSTEM and
Administrators full control (inheritable), entries for the protected runtime
or AppContainer packages that are neither inherited nor inherit-only (whatever
access they give), OWNER RIGHTS limited to read control, and exactly the
Explorer grant; it removes that grant and keeps every other entry as it is.
Every profile root that names the desktop user, and every entry directly in
each one to repair (at most 4096), is checked before the first change, and
nothing directly in or below a profile root is changed: a folder there that
inherited the grant (one without a protected DACL, which Gesher does not
create there) or that the desktop user owns, or a file there that has any
entry for the desktop user, that is not owned by SYSTEM, Administrators or a
service, or that gives access to anyone other than SYSTEM, Administrators,
OWNER RIGHTS, a service or an AppContainer package, is refused (exit code
`11`), because removing the root's entry would not undo **Continue** below it;
a link, or a file with a second hard link, is refused as a link (exit code
`12`). A protected folder there that carries an explicit grant of its own
(**Continue** chosen on that folder too) is left as it is. For `data`,
`stage`, `logs` and `tmp` the next start reports it at
`data.protected-directories.validate`, naming the folder. That stage covers
only those four, so
the next start does not report such a grant on `retired-app-state` or on a
portable profile's imported or previous data. After the last change the
helper checks the entries directly in each repaired profile root again and
reports an unfinished repair (exit code `1`) naming any that the check before
the first change would refuse.

**Logs folders.** Opening the device's logs folder
(`Gesher Protected Android\<desktop SID>\desktop-<profile hash>\logs`) in
Explorer one level at a time and choosing **Continue** at each level leaves
the grant on every level; once the levels above are repaired, the next start
reports `data.protected-directories.validate` with `protected_directory=logs`.
The broker validates `logs` as it validates the profile root, with the same
inheritable full control for the protected runtime and the device's system
server, so the helper accepts a `logs` folder under the same rules as a
profile root (above) and removes exactly the Explorer grant. Unlike the other
folders there, `logs` holds only log files, directly in it, which inherit its
permissions: the broker's and the device's logs, the `.logcat` files, which
also carry the broker's explicit read and write entry for their process's
AppContainer package, and the transport note `abstract-transport.log`, which
has protected permissions of its own. **Continue** gave each log file that
inherits the folder's permissions an inherited copy of the grant, which
removing the folder's entry does not undo, so the helper removes that copy
from those files in the same run, before it changes the folders, and keeps
every other entry on them, explicit or inherited, but one. The `.logcat` of
an app that runs without isolation (any `.logcat` but `system_server.logcat`)
also carries an explicit read and write entry for the desktop user, which the
broker gives it each time that app starts. The helper cannot tell that entry
from one that someone else added, so it removes it together with the
inherited copy (the file's backup holds both) rather than keep it; the broker
gives it again when the app next starts. It accepts one such entry only:
allowed, explicit, with no inheritance flags, with exactly the broker's read
and write access (`0x12019F`), on such a `.logcat`, and beside the inherited
copy. A log file there that the desktop user owns, that has any other entry
for the desktop user (that entry on `system_server.logcat` or on a file that
is not a `.logcat`, a second copy of it, or that entry without the inherited
copy; another explicit entry, another access mask, a second inherited copy or
a deny), that has an inherited entry while its own permissions are protected,
that is owned by anyone but SYSTEM, Administrators or the protected runtime
itself (for a file the device created), or that gives access to anyone other
than SYSTEM, Administrators, OWNER RIGHTS, a service or an AppContainer
package is refused (exit code `11`); so is any folder in `logs`, where Gesher
keeps none. A link, or a file with a second hard link, is
refused as a link (exit code `12`). Every `logs` folder that names the
desktop user, and every entry directly in each one to repair (at most 4096),
is checked before the first change, so a refusal changes nothing; a profile
without a `logs` folder is skipped (startup makes it). The profile roots and
the other folders in them are only traversed, never changed. After the last
change the helper checks the entries directly in each repaired `logs` folder
again and reports an unfinished repair (exit code `1`) naming any that the
check before the first change would refuse or change. The backups it writes
there sit beside the logs, so a diagnostics export collects them with the
logs (the filtered export removes the desktop user's SID and paths from them).
After **Repair permissions…**, sign out of Windows or restart before starting
Gesher, so that handles opened earlier by the desktop user's processes are gone.
This target covers only the `logs` folders of the installed device's profile
roots. A protected session that is not the installed device (the USB service
mode, `RunProtectedAndroid` without `persistent_device`) uses the desktop
user's `Gesher Protected Android\<desktop SID>` directory itself as its root
and keeps its logs in `Gesher Protected Android\<desktop SID>\logs`, which this
target does not cover: for that folder the helper finds no profile's `logs`
folder with the grant and changes nothing (exit code `10`, or `11` when the
profile roots have `logs` folders without it).

The repair does not cover the other folders of
`data.protected-directories.validate` (`data`, `stage` and `tmp` below a
profile root and Android's data roots in `data`). The application data below
those folders inherits their permissions, so **Continue** on one of them also
gave the desktop user access to the application files below it, at any
depth; removing the folder's one entry would not undo that, and the helper
does not rewrite the permissions of application data. For those folders, and
for a record without `protected_directory` (written before the broker named
the folder), the helper reports that the record does not show this grant
(exit code `10`) and changes nothing; export diagnostics. The
`data.abstract-transport.*` stages do not stop the device and need no repair
([below](#the-abstract-af_unix-transport-directory)).

| Helper exit code (`-FromStartupRecord`) | Meaning |
| --- | --- |
| `0` | The grant was removed and verified (for the installation-state chain and the `logs` folders, from each folder that carried it and, as its inherited copy, from the files directly in those folders, with the desktop user's read and write entry on an app's `.logcat`; for the profile roots, from each profile root that carried it); a backup was written in each folder repaired, and one for each file repaired in its folder |
| `10` | The last startup record does not show this grant (at `data.protected-directories.validate`, it names a folder other than `logs`, or none), or the directory it names no longer exists (for `data.installation-state-profile` or `data.desktop-private-root.validate`, there is no profile folder; for `protected_directory=logs`, no profile folder or no `logs` folder in any); nothing changed |
| `11` | Different or unexpected permissions or ownership; refused, nothing changed |
| `12` | A link (for the installation-state chain, the profile roots and the `logs` folders, also a file with a second hard link) or a location other than a fixed local drive; refused, nothing changed |
| `13` | The startup record could not be read; nothing changed |
| other | The repair did not complete (a backup may already have been written, for example when the permissions changed during it, or, for the installation-state chain, the profile roots and the `logs` folders, an entry added or changed during it would now be refused or changed by the check before the first change); export diagnostics |

#### From an administrator PowerShell

For this specific accidental grant, close Gesher/Explorer windows and open
Windows PowerShell **as administrator**, then invoke the installed helper with
the original desktop user's exact SID from a **full, private** diagnostics ACL report:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\Programs\Gesher\gesher-repair-protected-permissions.ps1" -DesktopSid 'S-1-5-21-REPLACE-WITH-THE-REPORTED-DESKTOP-SID'
```

Use the actual installation directory when it differs. When UAC uses a different
administrator account, keep the affected desktop user's SID; do not substitute
the administrator's SID. The SID is a local (`S-1-5-21-…`) or Microsoft Entra ID
(`S-1-12-1-…`) account. For a failure at `data.desktop-owner-root.validate`, add
`-Target DesktopOwnerRoot` to repair that user's
`Gesher Protected Android\<desktop SID>` directory instead of the container;
for a failure at `data.desktop-private-root.validate`, add
`-Target DesktopPrivateRoot` to repair that user's profile roots, as above;
for a failure at `data.protected-directories.validate` with
`protected_directory=logs`, add `-Target ProtectedLogs` to repair that user's
`logs` folders and the log files in them, as above.
For a failure at `data.installation-state-root`, `data.installation-state-owner`
or `data.installation-state-profile`, add `-Target InstallationStateRoot`,
`-Target InstallationStateOwner` or `-Target InstallationStateProfile`: the
helper then repairs that user's installation-state chain, as above.
`-ExecutionPolicy Bypass` applies to this process only;
it does not change the machine or user execution policy.

The helper pins the local ProgramData path and protected container (and, for
`DesktopOwnerRoot`, the desktop user's directory named by the validated SID), rejects
reparse points, and accepts only a SYSTEM-owned protected DACL with the exact
reported Explorer grant and the expected SYSTEM, Administrators, runtime and
AppContainer grants. It flushes a create-new, administrator-protected DACL backup
inside the repaired directory, using a root-relative native create on the held
directory handle with reparse refusal, before removing that **one ACE**. The resulting
DACL is verified on the same held directory object. For the installation-state
targets, the helper pins the 64-bit Program Files path (the broker's own
`FOLDERID_ProgramFilesX64`, not the process environment), the broker's directory and
`installation-state`, the `<desktop SID>` folder named by the validated SID and
every folder in it named `desktop-` followed by 64 lower-case hexadecimal
digits (at most 64, listed among at most 4160 entries of the `<desktop SID>`
folder, or the repair is refused; it opens no other name), and accepts only
a protected DACL owned by SYSTEM or, as the broker also accepts,
Administrators (the owner is
left as it is), with SYSTEM and Administrators full control, optionally OWNER
RIGHTS limited to read control, and exactly the Explorer grant: the broker
accepts no runtime or AppContainer grant on these folders, so neither does the
repair. A folder of the chain without any entry for the desktop user is left
as it is. It then opens every entry directly in each folder to repair (at most
4096), listed through the held folder handle and opened relative to it without
following links, and removes from each file the one inherited copy of the
Explorer grant, with its own create-new backup in that folder and a readback
on the same file, under the rules above; it opens nothing below those
entries. Paths are opened in their extended-length (`\\?\`) form, so a path
longer than `MAX_PATH` (a long SID and profile folder name) does not look
missing in Windows PowerShell 5.1. For `DesktopPrivateRoot`, it pins the local ProgramData path, the
container, the desktop user's directory named by the validated SID and every
folder in it named `desktop-` followed by 64 lower-case hexadecimal digits (at
most 64, listed as for the installation-state chain; it opens no other name),
accepts the profile roots under the rules in **Profile roots** above, and
opens the entries directly in each profile root to repair only to check them,
relative to the held folder and without following links. Owner, SACL and all other
ACEs remain unchanged; for the ProgramData targets, application files and
descendant DACLs remain unchanged too. The protected
inheritance boundary is preserved; Windows may normalize the DACL's
`AUTO_INHERITED` bookkeeping flag. The native startup trust check stays strict;
this is an explicit repair, never an automatic bypass.

The command prints the backup location (for the installation-state chain, one
per repaired folder and file; for the profile roots, one per repaired profile
root) and only reports that repair.
It does not certify the integrity of data previously exposed through altered
permissions, repair other directories, or promise that Android will start. If
another startup failure remains, export diagnostics again. Unknown trustees or
different grants/ownership cause refusal rather than a reset. A DACL change
observed after the backup was written stops the helper before it changes the
permissions; because the backup already exists, this is reported as an
unfinished repair, not a refusal. The before/after checks do not provide an atomic
compare-and-swap against another process already holding `WRITE_DAC`; stop other
administrative permission changes while running this explicit repair.
Do not apply a recursive ACL reset or delete application data to address this
error. Keep the backup for administrator investigation; restoring an insecure
DACL is not part of this helper. Each repair, from the Control Center or from
this command, writes a new `.gesher-root-dacl-<random>.txt` backup inside the
repaired directory, so backups accumulate there. They are readable only by
SYSTEM and Administrators, are not used by Gesher, and an administrator can
delete them once they are no longer needed.

### Private-directory startup reason codes

A protected startup failure while checking a private directory now records
`private_directory_reason=<code>` beside its fixed `stage` and Windows error.
The code is a closed literal such as `open`, `owner_untrusted`,
`ace_desktop_user`, `ace_capability` or `owner_normalize_set`; it contains no
path, SID, account name or security descriptor. The desktop-owner and profile
root stages distinguish validation from the later grant operation. At the
`data.protected-directories.*` stages the record also names the folder that
failed with `protected_directory=<token>`, a fixed token (`data`, `stage`,
`logs`, `tmp`, `media`, `media-0`, `data-data`, `user_de` or `user_de-0`) just
before the reason, never a path.

These diagnostics describe the operation that failed. They do not establish
who changed a directory, repair an ACL, change a validation decision or resolve
the underlying startup failure. The reason remains available in the filtered
export. A full export is not needed to share this fixed code.

### The abstract AF_UNIX transport directory

The protected broker binds applications' abstract AF_UNIX names to transport
files in `%ProgramData%\Gesher Protected Android\abstract-<16 hex digits>`
([network.md](network.md)). The protected session prepares that directory
after the desktop user's private root, in these startup stages:

| Stage | Step |
| --- | --- |
| `data.abstract-transport.name` | Name the directory from the hash of the environment's data root (a failure here stops startup) |
| `data.abstract-transport.validate` | Create it, or check it, as a protected root: SYSTEM or Administrators owner; SYSTEM, Administrators and the broker's account only |
| `data.abstract-transport.grant` | Grant the broker's account, inherited by its transports |
| `data.abstract-transport.verify` | Check it exactly as binderd will: a plain directory, a trusted owner, a protected DACL that grants SYSTEM, Administrators and the broker only |
| `data.abstract-transport.reset` | After a failure at one of the three steps above: remove the directory and everything in it, then make it again (the three steps once more) |
| `data.abstract-transport.link` | The removal found a junction, symbolic link or other reparse point (other than a transport, an AF_UNIX socket file) or a hard link at the directory's path or in it, and stopped there |

None of these stages, except `.name`, stops the device. The directory holds
only transports, which live as long as their broker. So when it fails a check
(for example, opening it in Explorer and choosing **Continue** adds an entry
for the desktop user, which fails `validate` with `win32=5` and
`private_directory_reason=ace_desktop_user`), the session removes it and makes
it again. Each entry is opened relative to its already open folder and never
through a link, so a link is never followed. If a link is there, the removal
fails, or the directory fails again after it is made again, the session starts
binderd without `--abstract-transport`. The device starts, and an application's
`bind` and `connect` of an abstract name fail with `EOPNOTSUPP`. A directory
that failed a check is never given to binderd. **Repair permissions…** is
never needed or offered for these stages, and the repair helper reports that
the record does not show its grant (exit code `10`). The helper never takes an
`abstract-…` directory for a desktop user's `<SID>` directory, and uninstalling
the protected runtime removes every `abstract-…` directory (the `<SID>`
directories beside them stay); a removal that fails is reported on the
`uninstall-service` error output and does not stop the uninstall.

Every start writes one line about it to `abstract-transport.log` in the
device's `logs` directory, which full diagnostics export collects. It has the
same fields as a startup record:

- `stage=data.abstract-transport.ready win32=0 … abstract_transport=ready`: the
  directory served as it was.
- `stage=<the step that refused it> win32=<its error> … abstract_transport=recreated`,
  with `private_directory_reason=<code>` when `validate` refused it: it was
  removed and made again, and serves.
- `stage=<the step that refused it> win32=<its error> … abstract_transport=unavailable unavailable_stage=<step> unavailable_win32=<error>`:
  abstract names are unavailable until a later start can make the directory.
  `unavailable_stage` is `data.abstract-transport.link`,
  `data.abstract-transport.reset` or the step that failed after the removal.
  An administrator can remove the link or the directory; the next start makes
  it again.

### Two copies of the data: `data.private-migration.target-conflict`

The first protected start (no migration journal for this desktop user and
profile, or an empty one) copies the old desktop data folder
(`%LOCALAPPDATA%\Gesher\data`) into the protected data folder. When the
protected data folder already exists
([ADR 0101](decisions/0101-existing-protected-data-at-first-migration.md)),
it decides as follows before anything is stopped or written but the journal
(with old data to copy, it looks again once the old runtime is stopped; see
the empty folder and the conflict below):

- If the Control Center's keep receipt names exactly this protected folder,
  it is kept as it is, with or without an old folder, and the old folder is
  left untouched (`data.private-migration.kept-target`, then `kept-commit`).
  A receipt that someone other than SYSTEM or Administrators could have
  written fails at `data.private-migration.kept-receipt`.
- If the old folder holds no files at all (only empty folders, with no
  extended attribute or alternate stream), the protected folder is kept the
  same way (`data.private-migration.legacy-empty`, then `kept-commit`). The
  empty old tree stays where it is; nothing reads it again.
- If there is no old folder and the protected folder holds data, it is kept
  the same way (`data.private-migration.legacy-absent`, then `kept-commit`):
  there is no older data to choose instead.
- If the protected folder is empty (no file or folder, extended attribute or
  alternate stream) and its owner and permissions are the protected ones, it
  is adopted and sealed with the protected permissions
  (`data.private-migration.target-adopt-seal`), then the old data is copied
  into it, or, with no old folder, it is used as the new empty data folder.
  Nothing needs to be done; a crash during the copy is recovered on the next
  start. The folder is looked at again after the old runtime is stopped,
  whatever the first look found: data that appeared meanwhile is the conflict
  below, an empty folder that appeared is adopted the same way, and another
  folder than the adopted one stops at `data.private-migration.target-adopt`
  with `win32=1656`. A protected folder that fails the permission check stops
  at `data.private-migration.target-existing-security` (or, when it would be
  kept, at `kept-target`, `legacy-empty` or `legacy-absent`) with `win32=5`;
  an EFS-encrypted one at `data.private-migration.target-existing-encrypted`
  with `win32=6002`.
- If Gesher may not read the protected folder (its permissions deny the
  broker listing it, reading its extended attributes or its security),
  whether it holds data cannot be told: it is neither adopted, kept nor
  offered as a choice, nothing is changed, and startup fails with
  `stage=data.private-migration.target-existing-unreadable win32=5`. Gesher
  creates this folder readable by SYSTEM, so its permissions were changed
  since; export diagnostics.
- If it holds anything and the old folder holds files, nothing is changed
  (nor stopped, unless the data appeared only while the old runtime was being
  stopped), and startup fails with
  `stage=data.private-migration.target-conflict win32=183`. Gesher 0.4.3 and
  earlier reported this case, empty folder included, as
  `stage=data.private-migration.source-authorization win32=183`.
- Earlier versions failed with `data.private-migration.empty-intent` and
  `win32=183` when the protected folder held data and there was no old
  folder; such a folder is now kept, as above.

The record carries no path. It stays whole in the filtered export.

A protected folder with data and no old folder that fails the permission
check (`stage=data.private-migration.legacy-absent win32=5`; `kept-target`
or `legacy-empty` with `win32=5` are the same check) is not kept and nothing
in it changes. The check looks at that folder alone: it must be owned by
SYSTEM, must not inherit its permissions, and may allow only SYSTEM,
Administrators, OWNER RIGHTS and the protected runtime's own identities.
Gesher creates it that way, so they were changed since; opening it in
Explorer and choosing **Continue** adds the desktop user. **Repair
permissions…** does not cover this folder: it removes that grant only from
the protected container, the desktop user's own
`Gesher Protected Android\<desktop SID>` folder and the broker's
installation-state folders, and for this record its
helper reports that the record does not show that grant and changes nothing
(exit code 10). Gesher has no repair for the data folder: do not reset its
permissions, take ownership of it or of what it contains, or move it to get
past the error (with no folder there, the next start creates a new, empty
data folder and the device starts without the data). Export diagnostics
instead; nothing is lost while the folder stays as it is.

#### Choose data, from the Control Center

When **Start Device** fails with exit code 183, the error dialog says that if
Gesher found two copies of its data, it stopped without changing either, and
offers **Choose data…**. The Control Center cannot read the broker's startup
record (only SYSTEM and Administrators can), so, as with **Repair
permissions…**, it offers the action for every start that fails with this
code and lets the helper decide. The choice dialog offers **Keep current
data** (the protected system's apps and data stay in use; the old desktop
folder is moved to a backup folder in the user's own Gesher folder) and
**Import older data** (the protected folder is moved to a recovery folder only
administrators can list, and the old desktop data is imported as on a first
start). Either way nothing is deleted, and Windows asks for administrator
approval. The Control Center passes only the SID of the desktop user it runs
as, read before elevation, and the answer.

The installed `gesher-resolve-data-conflict.ps1 -FromStartupRecord` continues
only when `protected-startup.log` in the `Gesher Raw USB Broker` directory is
exactly that record, and only while no non-empty `data-migration-*.journal`
exists for this user and profile (a journal means the account has begun or
finished a migration, so the machine-wide record is not this account's first
migration). It handles the default desktop profile. It takes the desktop
user's local application data folder from the account's Windows profile and
requires the old data folder to be inside the profile path Windows lists for
the SID (`HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList`),
and the old `data` folder and its `Gesher` parent to be owned by the desktop
user (or by SYSTEM, for a remnant an earlier migration sealed, or by the
Administrators group, for a folder an elevated administrator created). It pins every
component of the paths without following links and moves the folder that is
not used, whole:

```
Keep current data:
%LOCALAPPDATA%\Gesher\data-conflict-backup\<UTC time>-keep-protected-<id>\
    legacy-data\     (the old desktop data folder)
    choice.txt       (what was moved from where, started and completed times)

Import older data:
<Program Files>\Gesher Raw USB Broker\installation-state\<desktop SID>\desktop-<profile hash>\data-conflict-recovery\<UTC time>-import-legacy-<id>\
    protected-data\  (the protected data folder)
    choice.txt
```

The backup in `%LOCALAPPDATA%\Gesher` is created with the permissions it
inherits from the user's Gesher folder, so the user can open it and copy files
out of it without an administrator; the moved folder keeps its own
permissions. Uninstalling Gesher removes `%LOCALAPPDATA%\Gesher`, this backup
included, as it removes the old data folder itself. The
recovery folder under the broker's installation directory is created for
SYSTEM and Administrators only, so only they can list it; the moved protected
folder keeps its own protected permissions (SYSTEM, Administrators and the
protected runtime's identities), so it never becomes readable by the desktop
user. Gesher never reads either folder again by itself, and backups
accumulate; delete them once they are no longer needed (see **Going back**
below first). `choice.txt` is written before the move: a
record without `Completed UTC` means the move did not finish (a `Not moved
UTC` line says it failed and nothing was moved). The helper creates it once
and holds it open until it ends, writing every later line through that
handle. For **Keep current data** the
helper first writes `data-migration-keep-protected` beside the migration
journals. It names the protected data folder by volume and file identity, and
the next start keeps exactly that folder (`data.private-migration.kept-target`,
`kept-commit`), also when Gesher itself has created the old folder again in
the meantime. If the move then fails, the receipt is removed again, and the
record says `Keep receipt removed` or, if that failed, `Keep receipt not
removed` with the Windows error. **Import older data** first removes an
earlier keep receipt (`Removed earlier keep receipt UTC`); if it cannot, it
moves nothing (exit 1). The move is verified by identity: the moved folder is
at its destination, and nothing with its identity is left under the old name.

| Helper exit code (`-FromStartupRecord`) | Meaning |
| --- | --- |
| `0` | The folder that is not used was moved into its backup or recovery folder and verified |
| `10` | The last startup record is not this conflict, a migration journal exists for this account, or one of the folders is no longer there; nothing changed |
| `11` | A folder's owner is not what Gesher or the desktop user creates, or the old data folder is outside the account's Windows profile; refused, nothing changed |
| `12` | A link, a location other than a fixed local drive, or the folder to move on another volume than its destination; refused, nothing changed |
| `13` | The startup record could not be read; nothing changed |
| `14` | The folder to move is open in another program; nothing was moved (close it, start the device again, then choose) |
| other | The move did not complete (or an earlier keep receipt could not be removed); export diagnostics |

#### Going back

A choice can be undone; nothing was deleted. Do every step with the device
stopped (**Stop Device**), and move folders whole, on the same drive, so they
keep their own permissions. What to do depends on whether the device has
started since the choice: the first start after it records the outcome in the
account's migration journal (`data-migration-<hash>.journal` in
`<Program Files>\Gesher Raw USB Broker\installation-state\<desktop SID>\desktop-<profile hash>\`,
which only administrators can change), and from then on every start uses
exactly the protected folder that journal names and nothing else.

Make the moves below from an elevated shell (for example `Move-Item` in
Windows PowerShell run as administrator), not in File Explorer. File Explorer
cannot open these protected folders without administrator rights, and choosing
its **Continue** adds a permission for your own account to each folder it
opens; the protected startup then refuses to start (`win32=5` with
`private_directory_reason=ace_desktop_user`, for the broker's folders at
`stage=data.installation-state-root`, `-owner` or `-profile`). **Repair
permissions…** removes that permission from the `installation-state` folders
(and its inherited copies from the files directly in them) and from the top
two `Gesher Protected Android` folders only (see above), not from the data
folders below them.

That directory also holds records of the protected data folder in use: for
each app, `package-identity-<id>.journal` (whether the app runs isolated, and
the identities of its folders inside the protected data folder), and for each
change of an app's isolation its own `data-migration-<hash>.journal` and
`migration-*-<id>` archive of that app's earlier files. Against another data
folder they name folders that are not there, and the app or the start fails
(for example with `win32=1656`, `ERROR_NOT_SAME_OBJECT`). So when going back
after a start, an administrator moves the account's **migration records**
with the folder they describe: every item in that directory whose name starts
with `data-migration-` (the journals and the `data-migration-keep-protected`
receipt), `package-identity-` or `migration-`. Everything else there stays
(the `Gesher.A.…` folders, `revoked.…` files, `documents-drive` and
`data-conflict-recovery`). With no records, the next start is a first start
again, and every app starts isolated: an app the restored data runs without
isolation is refused when it is opened until **Disable isolation…** is chosen
for it again in the Control Center's **Isolation** menu; its data is not
affected. Go back after a start only if no app that both copies hold was
uninstalled since the choice: Gesher records an uninstalled app's identity
outside the data folder and refuses it if the restored data still holds it,
and the device then does not start (`installation.owner-journal`). In that
case, export diagnostics instead.

- **Keep current data, device not started since.** Move `legacy-data` from its
  backup folder back as `%LOCALAPPDATA%\Gesher\data` (if a `data` folder was
  created there since, move it aside first). The keep receipt would still keep
  the protected data, and Start Device would then use it, so instead an
  administrator runs the installed helper again from an elevated PowerShell,
  with the desktop user's SID (`whoami /user` in the user's own session):
  `powershell -NoProfile -ExecutionPolicy Bypass -File "<folder>\gesher-resolve-data-conflict.ps1" -DesktopSid <SID> -Choice ImportLegacy -FromStartupRecord`.
  Gesher installs the helper only in its installation folder (by default the
  desktop user's `%LOCALAPPDATA%\Programs\Gesher`; there is no copy under
  Program Files), which the desktop user and the programs they run can
  change. So do not run it from there as administrator: copy it into a new
  folder only administrators can change (for example under
  `%ProgramFiles%`), check that it is the file Gesher installed (for example
  by comparing its `Get-FileHash` with the same Gesher version's copy on a
  computer you trust), and give that folder as `<folder>`. It removes the
  receipt and moves the protected folder into the recovery folder, as
  **Import older data** does; the next start imports the older data.
- **Keep current data, device started since.** The journal names the kept
  protected folder, so putting `legacy-data` back alone changes nothing. To
  import the older data instead, an administrator moves the protected data
  folder (`%ProgramData%\Gesher Protected Android\<desktop SID>\desktop-<profile hash>\data`)
  into a folder only administrators can open on the same drive, such as a
  new folder inside the `data-conflict-recovery` folder beside the journal,
  and moves the account's migration records (above), the keep receipt
  included, there too; then `legacy-data` is moved back as
  `%LOCALAPPDATA%\Gesher\data` (moving aside any `data` folder created there
  since). The next start is a first start again and imports it.
- **Import older data, device not started since.** An administrator moves
  `protected-data` from its recovery folder back as the protected data folder
  (`%ProgramData%\Gesher Protected Android\<desktop SID>\desktop-<profile hash>\data`).
  The next start finds both copies again, stops at
  `data.private-migration.target-conflict`, and offers **Choose data…** again.
- **Import older data, device started since.** That start copied the older
  data into a new protected data folder, kept an administrator-only archive of
  the original files beside the journal (`migration-originals-<id>`, with
  `migration-identities-<id>` and `migration-readonly-<id>`), and removed
  the files from the old desktop folder, leaving its folders. To return to the
  earlier protected data, an administrator moves the new protected data folder
  into a new folder inside the `data-conflict-recovery` folder beside the
  journal, moves the account's migration records (above), these archives
  included, there too, and moves `protected-data` back as the protected data
  folder. The
  next start finds no journal and an old folder without files (or none) and
  keeps the restored folder as it is (`data.private-migration.legacy-empty` or
  `legacy-absent`, then `kept-commit`); if the old folder holds files again,
  it stops at the conflict and offers the choice. Without moving the
  journal, the start fails with `win32=1656` (`ERROR_NOT_SAME_OBJECT`),
  because the journal names the imported folder.

Do not move or delete data folders by hand otherwise, to get past this error:
the next start treats whatever it finds as the user's data.
