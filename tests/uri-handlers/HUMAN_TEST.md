# Human test: Windows mailto, tel, sms and geo handlers, and Add to calendar

From the PR's HUMAN_TEST.md, section A. Run on Windows 10/11 from a checkout of this branch.

## 1. Windows host test (x64 Native Tools Command Prompt for VS 2022)

```
cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 compat\devsvc\url_handlers_win.cc tests\uri-handlers\url_handlers_windows_test.cc /Fe:url-handlers-test.exe shlwapi.lib shell32.lib advapi32.lib
url-handlers-test.exe
```

Expected (the `info` lines depend on the machine; everything else exactly):

```
ok   empty:  is invalid scheme
ok   leading digit: 1tel is invalid scheme
ok   space: mail to is invalid scheme
ok   colon: mailto: is invalid scheme
ok   path: ..\mailto is invalid scheme
ok   too long: aaaa...a is invalid scheme
ok   unregistered scheme: gesher-test-<pid>-cmd is not registered
ok   per-user protocol with an open command: gesher-test-<pid>-cmd is registered
ok   "URL Protocol" without a handler: gesher-test-<pid>-bare is not registered
ok   after removal: gesher-test-<pid>-cmd is not registered
info mailto: registered (hr 0x00000001)
info tel: registered (hr ...)          <- "registered" if Phone Link (or another app) handles tel:
info sms: ...
info geo: ...
info http: registered (hr 0x00000001)
url-handlers PASSED: 11 checks, 0 failures
```

Exit code 0. Nothing opens. The test writes and removes
`HKCU\Software\Classes\gesher-test-<pid>-cmd` and `-bare` only.

## 2. Probe: what Windows reports per scheme

```
cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DUNICODE /D_UNICODE compat\devsvc\url_handlers_win.cc tests\uri-handlers\url_handler_probe.cc /Fe:url-handler-probe.exe shlwapi.lib shell32.lib user32.lib advapi32.lib
url-handler-probe.exe
```

Expected: one block per scheme (`mailto`, `tel`, `sms`, `smsto`, `geo`, `http`), e.g.

```
mailto: registered
    app: Outlook          (or Mail, Thunderbird, ...)
    AppUserModelID: ...
    command: ...          (or "(none, hr ...)" for a packaged app)
    DelegateExecute: ...  (a CLSID for a packaged app)
```

Please paste the full output into the PR conversation. Two things to look for:

- Each scheme that shows an `app:` must say `registered`, and each that says
  `not registered` must have neither a command nor a DelegateExecute. A scheme that
  shows an app but `not registered` is a bug (the lookup misses that kind of handler).
- `smsto` is expected to be `not registered` on most machines; Gesher asks Windows
  about `sms` for both `sms:` and `smsto:`.

Then launch each registered scheme exactly as Gesher will:

```
url-handler-probe.exe --open "mailto:a@example.com?cc=b@example.com&subject=Gesher%20test&body=line%201%0D%0A%D7%A9%D7%9C%D7%95%D7%9D"
url-handler-probe.exe --open "tel:+972501234567"
url-handler-probe.exe --open "sms:+972501234567?body=%D7%A9%D7%9C%D7%95%D7%9D"
```

Expected:
- mailto: a new message in the default mail app, To `a@example.com`, Cc
  `b@example.com`, subject `Gesher test`, body two lines, the second `שלום`.
- tel: (only if registered) **record whether the handler shows the number and waits
  for you to press Call, or places the call immediately.** Android's DIAL requires
  the first. If it calls immediately, say so in the PR: the DIAL activity must then be
  withdrawn.
- sms: (only if registered) a new message to the number with body `שלום`, not sent.

## 3. ART services test (needs the full Gesher build)

Build in WSL as in README.md "Building":

```
tools/fetch-aosp.sh
python3 tools/toolchain/prepare_pthread_cancel.py build
export GESHER_HOST_PTHREAD_SELECTION=publisher-cancel
export GESHER_PTHREAD_CANCEL_RECEIPT="$PWD/out-pthread-cancel/pthread-cancel-receipt.json"
export GESHER_PTHREAD_CANCEL_RECEIPT_SHA256="$(sha256sum "$GESHER_PTHREAD_CANCEL_RECEIPT" | cut -d' ' -f1)"
gesher_llvm="$PWD/out-pthread-cancel/llvm-mingw-20261006-ucrt-ubuntu-22.04-x86_64"
cmake --fresh -S . -B out -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-llvm-mingw.cmake \
  -DLLVM_MINGW="$gesher_llvm" -DCMAKE_PROJECT_INCLUDE="$PWD/tools/toolchain/pthread_cancel_link.cmake"
ninja -C out
tests/build-test-apps.sh out/test-apps
```

Then on Windows, in PowerShell from the checkout:

```
tests/windows/run-tests.ps1 -Dir <path to out> -Shard services
```

Expected among the results: `services: mailto/tel/sms/geo resolve and open only through
a registered Windows handler; otherwise no activity` passes, and its output has one
line per scheme, for example

```
UriHandlerIntentTest: mailto Windows handler registered: resolves and opens mailto:a@example.com?subject=Gesher%20test
UriHandlerIntentTest: tel Windows handler registered: resolves and opens tel:+15550100
UriHandlerIntentTest: sms Windows handler not registered: no activity, START_INTENT_NOT_RESOLVED
UriHandlerIntentTest: geo Windows handler not registered: no activity, START_INTENT_NOT_RESOLVED
UriHandlerIntentTest: CALL, mms and SEND message/rfc822 have no Windows handler activity
UriHandlerIntentTest all passed
```

The registered/not registered words must match step A2's probe. Nothing opens (the
test replaces the opener). The `services: a browser for apps...` check must still pass.

## 4. End to end with a real app (not yet run by the author)

Install the Gesher built in A3 (`out/installer/gesher-setup-*.exe`, or the package
job's installer) and an app with a "Contact us" / "Send feedback" e-mail action and,
if available, a "Call" or "Text us" link (for example a store, bank or delivery app).

1. Tap the e-mail action. Expected: the Windows mail app opens a new message with the
   app's address, subject and body. The system log (`%LOCALAPPDATA%\Gesher\logs`) has
   `startActivity: Windows external URL opened (mailto)`.
2. Tap a phone link. Expected: as in A2 for `tel:` when registered; when Windows has no
   `tel:` handler, the app shows its own "no app" message (it received
   `ActivityNotFoundException`) and nothing opens.
3. Temporarily remove the default for `mailto` is not possible in Windows 11 settings;
   to see the "no handler" path instead, use a scheme the machine has no handler for
   (A2 shows which, typically `geo`): an app's "Show on map" button must report "no
   app", not open anything.

## 5. Add to calendar (`ACTION_INSERT` of a CalendarContract event)

Run on Windows 10/11. Steps 1 and 2 need no Gesher build; step 3 needs the Gesher of
A3 and the probe app `calendarinsert.apk`, which `framework.yml` builds into `out/app`
(`tests/apps/calendarinsert/build.sh out/app --framework-res ... --framework-classes ...`).

### 5.1 Windows host test (x64 Native Tools Command Prompt for VS 2022)

```
cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 compat\devsvc\url_handlers_win.cc compat\devsvc\calendar_event_win.cc tests\uri-handlers\calendar_event_windows_test.cc /Fe:calendar-event-test.exe shlwapi.lib shell32.lib ole32.lib uuid.lib advapi32.lib user32.lib
calendar-event-test.exe
```

Expected: every line `ok`, then `calendar-event PASSED: 35 checks, 0 failures`, exit
code 0. The `info` lines depend on the machine:

```
info .ics: registered (hr 0x...)     <- "not registered" when no app opens .ics files
info event folder: C:\Users\<you>\AppData\Local\Gesher\calendar-events
info event folder with GESHER_PROFILE: C:\Users\<you>\AppData\Local\Temp\gesher-calendar-test-<pid>\profile\calendar-events
```

Nothing opens. The test writes and removes `HKCU\Software\Classes\.gtcal<pid>`,
`.gtbare<pid>` and their ProgIDs, and a folder in `%TEMP%`; it creates
`%LOCALAPPDATA%\Gesher\calendar-events` if it is missing.

### 5.2 Host contracts (any OS with JDK 21 and Python 3)

```
python3 tools/test_uri_handler_contracts.py
```

Expected last line: `calendar insert contracts: <n> checks passed`. They compare the
written events with `tests/uri-handlers/calendar/*.ics` line by line (the files are
kept with LF line ends; that each written line ends in CRLF and is folded at 75
octets is checked on its own) and check each
`VTIMEZONE` against Java's zone rules.

### 5.3 The probe app, end to end

Install the Gesher built in A3, then start each probe activity in turn, for example

```
gesher-app out\app\calendarinsert.apk --activity .TypeOnlyActivity
```

Each prints `calendarinsert: <case>: resolveActivity=...` and then `started` or
`ActivityNotFoundException`, and finishes. Gesher's system log
(`%LOCALAPPDATA%\Gesher\logs`) has `startActivity: Windows calendar event opened (ics)`
for each opened event. Record the default `.ics` app (step 5.1's `info .ics` line,
and its name in Settings > Apps > Default apps > `.ics`).

With a default `.ics` app (Outlook, or Windows Calendar / new Outlook):

| Activity | Expected |
| --- | --- |
| `.TypeOnlyActivity` | `resolveActivity=ComponentInfo{com.gesher.urihandlers/com.gesher.urihandlers.WindowsCalendarActivity}`, `started`. The calendar app shows a new, unsaved event: title `Gesher probe: dentist, room 3`, tomorrow 09:30-10:15 Israel time (shown in the PC's time zone), location `Herzl St 1, Haifa`, description in two lines (`Second line; with a semicolon`), weekly, 4 times, attendees `dana@example.com` and `noa@example.org` (Outlook may show it as a meeting request), busy. |
| `.DataOnlyActivity` | The same as `.TypeOnlyActivity` (`ACTION_INSERT` of `content://com.android.calendar/events`). |
| `.WeeklyByDayActivity` | It prints the start (tomorrow 00:30 on the PC's clock) and `BYDAY=<day>`. The event repeats 4 times, **every occurrence on that weekday at 00:30**. On a PC east of UTC (Israel), 00:30 is the previous day in UTC: before this fix the repeats fell a day later. |
| `.AcrossClockChangeActivity` | It prints the PC's time zone, its next clock change (offsets and local time) and the first start: 10:00, two weeks before the day of the change, with `BYDAY=<day>`. The event repeats 6 times on that weekday, two before the change and four on or after it, **every occurrence at 10:00**, the same local hour after the change as before it (open the fourth and fifth occurrences, after the change, and check their start). On a PC whose zone has no clock change ahead (for example Asia/Tokyo) it prints `has no clock change ahead; nothing started`: set the PC's time zone to one that has, such as Israel or Pacific Time, and run it again. |
| `.HebrewAllDayActivity` | A two-day all-day event a week from today: the Hebrew title, location and two-line description exactly as in the activity's source, including `,`, `;` and `\`; free (not busy). |
| `.ChooserActivity` | Gesher's chooser titled `Add to calendar` with the row `Windows calendar app`; choosing it opens the event as `.TypeOnlyActivity` does. |
| `.ExistingEventActivity` | `resolveActivity=null`, `ActivityNotFoundException`; nothing opens (no PC app has event 42), and the log has `startActivity: nothing handles Intent { act=android.intent.action.EDIT ... }`. |

In each case, save the event in the calendar app and check the saved event too, then
delete it. Look at the `.ics` files in `%LOCALAPPDATA%\Gesher\calendar-events` (or
`<profile>\calendar-events` with `GESHER_PROFILE`, and `GesherPortable\Data\calendar-events`
for the portable package): one per opened event. They are removed by the first event
opened more than a day after they were written.

Without a default `.ics` app (remove it in Settings > Apps > Default apps, or test on a
PC without Outlook or Windows Calendar): every activity but the chooser prints
`resolveActivity=null` and `ActivityNotFoundException`, nothing opens, the chooser offers
no `Windows calendar app`, and the system log has
`startActivity: Windows calendar event unavailable (ics)` for each insert.

Please paste the probe output, the calendar app's name and version, and what it showed
for each case into the PR conversation, with anything that differs from the table.

### 5.4 Importing repeating events in Outlook

Open each file of `tests/uri-handlers/calendar` below (the events step 5.2 checks byte
for byte) in classic Outlook (double-click it, or File > Open & Export > Import/Export)
and in new Outlook (drag it into the calendar, or open it from File Explorer with new
Outlook as the default `.ics` app). Look at the series before saving it, then save it,
check it again and delete it.

| File | Expected, in classic and in new Outlook |
| --- | --- |
| `recurring-jerusalem-marches.ics` | A weekly series, Thursdays 10:00-11:00 Israel time from 18 March 2027 through 3 April 2031 (UNTIL is 10 April 2031 00:00 UTC). Shown in Israel time (set the PC or Outlook's time zone to Jerusalem), **every occurrence is at 10:00**; check the Thursday before and after each March change: 25 March and 1 April 2027, 23 and 30 March 2028, 22 and 29 March 2029, 28 March and 4 April 2030, 27 March and 3 April 2031. Outlook accepts the file with no time zone error. |
| `recurring-london-summer.ics` | Ten daily occurrences, 15 to 24 July 2027, **each at 17:00-18:00 London time** (British Summer Time, 16:00 UTC), not 16:00 or 18:00; the series' time zone is accepted (its only observance is a standard one at +01:00). |

Please paste the Outlook versions and what each showed into the PR conversation.
