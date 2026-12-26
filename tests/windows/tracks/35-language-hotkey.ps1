# Windows' input-language hotkey, Left Alt+Shift, in a real Gesher window
# (docs/input.md "Legacy input-language hotkey in installed protected apps").
# Dot-sourced by run-tests.ps1 in the windowing shard, before 35-ime.ps1.
#
# An installed protected app's window runs as the protected runtime's private
# account, whose profile need not carry the desktop user's Alt+Shift
# assignment. The desktop resources helper publishes whether that user has it
# (gesher-filesystem-host.exe --desktop-locale, sealed by the service under
# GESHER_DESKTOP_RESOURCES) and the window (gesher_window.cc) then selects the
# next input language itself when Windows did not. This shard has no protected
# runtime service (only the package job's optional USB authority run installs
# one), but the window's code is the same in a single process: imeapp.apk
# (tests/apps/imeapp, as in 35-ime.ps1) runs with GESHER_DESKTOP_RESOURCES
# naming a publication this track writes as the service does (state.properties
# around locale.properties), locale.properties being the real
# gesher-filesystem-host.exe --desktop-locale output for this user. Keys go to
# the foreground window with SendInput; the input language is the window
# thread's (GetKeyboardLayout), followed while the keys are sent and after.
#   1. Left Alt+Shift assigned (HKCU\Keyboard Layout\Toggle Hotkey and
#      Language Hotkey 1): the helper publishes it; Alt+Shift selects the next
#      loaded language exactly once (Windows and the fallback never both), and
#      again (back, with two); Alt+Shift+Tab does not switch; Right Alt
#      (AltGr)+Shift switches as in a plain Win32 window; Alt held with Shift
#      tapped twice switches twice, as Windows does.
#   2. No language hotkey (Toggle 3): the helper publishes it; a plain window
#      no longer switches (Windows read the setting again), nor the Gesher one.
#   3. The fallback alone: Windows' hotkey still off, as for the protected
#      account, but the publication says the desktop user assigned it:
#      Alt+Shift switches there and back; Alt held with Shift tapped twice
#      switches twice; Alt+Shift+Tab and Right Alt+Shift do not; an unready
#      publication (ready=false) disables it.
# The plain window's results are recorded (INFO and the step summary) as the
# Windows reference. The Toggle values, the session's loaded layouts and the
# publication are restored or removed afterwards.
. "$PSScriptRoot/../graphics/WindowChecks.ps1"
if (-not ('ImeInput' -as [type])) { Add-Type -Path "$PSScriptRoot/../ime/ImeInput.cs" }
if (-not ('LanguageHotkey' -as [type])) { Add-Type -Path "$PSScriptRoot/../ime/LanguageHotkey.cs" }

$bcpLang = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
$dvmLang = @("-Xbootclasspath:$bcpLang", "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false')
$lhToggleKey = 'HKCU:\Keyboard Layout\Toggle'
$lhToggleNames = @('Hotkey', 'Language Hotkey')
$lhVk = @{ LAlt = [LanguageHotkey]::LAlt; RAlt = [LanguageHotkey]::RAlt; LShift = [LanguageHotkey]::LShift; Tab = [LanguageHotkey]::Tab }
$lhChord = @('LAlt+', 'LShift+', 'LShift-', 'LAlt-')
$lhTabChord = @('LAlt+', 'LShift+', 'Tab+', 'Tab-', 'LShift-', 'LAlt-')
$lhAltGrChord = @('RAlt+', 'LShift+', 'LShift-', 'RAlt-')
$lhShiftTwice = @('LAlt+', 'LShift+', 'LShift-', 'LShift+', 'LShift-', 'LAlt-')
$script:lhSummary = [Collections.Generic.List[string]]::new()
$script:lhFailed = $false
$script:lhGeneration = 0

function LhCheck([string] $Name, [bool] $Ok, [string] $Seen) {
  $line = "language hotkey: $Name$(if ($Seen) { " ($Seen)" })"
  if ($Ok) {
    Write-Host "PASS  $line"
  } else {
    Write-Host "FAIL  $line"
    $script:failed++
    $script:lhFailed = $true
  }
}

# Diagnostics only: the log and the step summary.
function LhInfo([string] $Text) {
  Write-Host "INFO  language hotkey: $Text"
  $script:lhSummary.Add($Text)
}

function LhHex([long] $Hkl) { '{0:x8}' -f $Hkl }

function LhLoaded { (@([LanguageHotkey]::Layouts()) | ForEach-Object { LhHex $_ }) -join ' ' }

# The language Windows and the fallback (NextInputLanguage) select after
# $Hkl: the next loaded layout, in GetKeyboardLayoutList's order.
function LhNext([long] $Hkl) {
  $list = @([LanguageHotkey]::Layouts())
  $at = [Array]::IndexOf($list, $Hkl)
  if ($at -lt 0 -or $list.Count -lt 2) { return [long] 0 }
  return [long] $list[($at + 1) % $list.Count]
}

# Sends $Steps ('LAlt+' presses Left Alt, 'LAlt-' releases it) to the
# foreground window, 60 ms apart, and returns the input languages $Hwnd's
# thread had meanwhile and for $SettleMs after: each distinct one in order.
function LhSend([IntPtr] $Hwnd, [string[]] $Steps, [int] $SettleMs = 2500) {
  $trail = [Collections.Generic.List[string]]::new()
  $note = {
    $layout = LhHex ([ImeInput]::ThreadLayout($Hwnd))
    if ($trail.Count -eq 0 -or $trail[$trail.Count - 1] -ne $layout) { $trail.Add($layout) }
  }
  & $note
  foreach ($step in $Steps) {
    $vk = $lhVk[$step.Substring(0, $step.Length - 1)]
    if (-not [LanguageHotkey]::Key($vk, $step.EndsWith('-'))) { Write-Host "INFO  language hotkey: SendInput refused $step" }
    Start-Sleep -Milliseconds 60
    & $note
  }
  $clock = [Diagnostics.Stopwatch]::StartNew()
  while ($clock.ElapsedMilliseconds -lt $SettleMs) {
    Start-Sleep -Milliseconds 20
    & $note
  }
  return , $trail.ToArray()
}

# Brings $Hwnd to the foreground with none of the chord's keys held and waits
# until its thread's input language is steady (an activation can change it,
# the user's input language being shared by every window). Why not, or ''.
function LhReady([IntPtr] $Hwnd) {
  $held = [LanguageHotkey]::ReleaseHeld()
  if ($held) { Write-Host "INFO  language hotkey: released keys still held: $held" }
  if (-not [ImeInput]::Foreground($Hwnd)) {
    return 'the window is not the foreground window (foreground 0x{0:x})' -f [ImeInput]::GetForegroundWindow().ToInt64()
  }
  $last = [ImeInput]::ThreadLayout($Hwnd)
  $steady = 0
  $deadline = (Get-Date).AddSeconds(5)
  while ($steady -lt 8 -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 50
    $now = [ImeInput]::ThreadLayout($Hwnd)
    if ($now -eq $last) { $steady++ } else { $steady = 0; $last = $now }
  }
  if ([ImeInput]::GetForegroundWindow() -ne $Hwnd) { return 'the window lost the foreground before the keys' }
  return ''
}

# One checked case: $Steps sent to $Hwnd, $Switches (0, 1 or 2) changes, each
# to the next loaded language, expected and no other. A failure runs once more (the
# runner's retry budget, as Check), and a pass on the retry says so.
function LhCase([string] $Name, [IntPtr] $Hwnd, [string[]] $Steps, [int] $Switches) {
  $first = ''
  while ($true) {
    $trail = @()
    $problem = LhReady $Hwnd
    if (-not $problem) {
      $before = [ImeInput]::ThreadLayout($Hwnd)
      $want = LhHex (LhNext $before)
      $trail = LhSend $Hwnd $Steps
      $want2 = LhHex (LhNext (LhNext $before))
      if ($Switches -eq 2 -and -not ($trail.Count -eq 3 -and $trail[1] -eq $want -and $trail[2] -eq $want2)) {
        $problem = "expected exactly two switches, $(LhHex $before) -> $want -> $want2"
      } elseif ($Switches -eq 1 -and -not ($trail.Count -eq 2 -and $trail[1] -eq $want)) {
        $problem = "expected exactly one switch, $(LhHex $before) -> $want$(if ($trail.Count -eq 1) { ', saw none (or a switch and back between samples)' })"
      } elseif ($Switches -eq 0 -and $trail.Count -ne 1) {
        $problem = "expected no switch from $(LhHex $before)"
      }
    }
    $seen = "keys $($Steps -join ' '); layouts seen $(if ($trail) { $trail -join ' -> ' } else { 'none' }); loaded $(LhLoaded)"
    if (-not $problem) {
      if ($first) {
        LhCheck $Name $true "$seen; passed on retry, first attempt: $first"
        Register-RetriedCheck "language hotkey: $Name" $first
      } else {
        LhCheck $Name $true $seen
      }
      return $trail
    }
    if (-not $first -and (Use-CheckRetry "language hotkey: $Name" "$problem; $seen" '')) {
      $first = "$problem; $seen"
      continue
    }
    LhCheck $Name $false "$problem; $seen$(if ($first) { "; the retry failed too, first attempt: $first" })"
    return $trail
  }
}

# Records (never checks) what $Steps do to $Hwnd. The number of switches, or -1.
function LhRecord([string] $Name, [IntPtr] $Hwnd, [string[]] $Steps) {
  $problem = LhReady $Hwnd
  if ($problem) {
    LhInfo "${Name}: not recorded, $problem"
    return -1
  }
  $trail = LhSend $Hwnd $Steps
  LhInfo "${Name} ($($Steps -join ' ')): $($trail.Count - 1) switch(es), layouts $($trail -join ' -> ')"
  return $trail.Count - 1
}

# Sets Toggle's Hotkey and Language Hotkey (1 Left Alt+Shift, 3 none) and has
# Windows read them again.
function LhSetToggle([string] $Value) {
  if (-not (Test-Path -LiteralPath $lhToggleKey)) { New-Item -Path $lhToggleKey | Out-Null }
  foreach ($name in $lhToggleNames) {
    New-ItemProperty -LiteralPath $lhToggleKey -Name $name -PropertyType String -Value $Value -Force | Out-Null
  }
  if (-not [LanguageHotkey]::RefreshToggle()) { Write-Host 'INFO  language hotkey: SPI_SETLANGTOGGLE failed' }
  Start-Sleep -Seconds 2
}

# Toggle's Hotkey and Language Hotkey now, as text.
function LhToggleText {
  ($lhToggleNames | ForEach-Object {
    $value = (Get-ItemProperty -LiteralPath $lhToggleKey -Name $_ -ErrorAction SilentlyContinue).$_
    "$_=$(if ($null -eq $value) { 'unset' } else { $value })"
  }) -join ', '
}

# The real desktop helper's locale publication for this user.
function LhDesktopLocale {
  $out = @(& $lhHost --desktop-locale 2>&1)
  $code = $LASTEXITCODE
  $text = (($out | ForEach-Object { "$_" }) -join "`n") + "`n"
  $value = [regex]::Match($text, '(?m)^altShiftInputLanguage=([^\n]*)$').Groups[1].Value
  $complete = $code -eq 0 -and $text -match '(?m)^localeName=' -and $text -match '(?m)^uiLanguages='
  return @{ Text = $text; Value = $value; Complete = $complete; Seen = "exit $code, altShiftInputLanguage=$value" }
}

# Writes one publication file (the window reads them without sharing writes:
# wait out a read in progress).
function LhWrite([string] $Name, [string] $Text) {
  $path = Join-Path $lhPublication $Name
  for ($i = 0; ; $i++) {
    try {
      [IO.File]::WriteAllText($path, $Text, [Text.Encoding]::ASCII)
      return
    } catch [IO.IOException] {
      if ($i -ge 40) { throw }
      Start-Sleep -Milliseconds 50
    }
  }
}

# A new generation, as DesktopResources::Refresh writes it: not ready, the
# locale, then ready (unless $Ready is false).
function LhPublish([string] $Locale, [bool] $Ready = $true) {
  $script:lhGeneration++
  LhWrite 'state.properties' "ready=false`ngeneration=$($script:lhGeneration)`n"
  LhWrite 'locale.properties' $Locale
  if ($Ready) { LhWrite 'state.properties' "ready=true`ngeneration=$($script:lhGeneration)`n" }
}

# The window thread back on $Hkl (asked until it has it).
function LhSwitchBack([IntPtr] $Hwnd, [long] $Hkl) {
  $deadline = (Get-Date).AddSeconds(20)
  while ([ImeInput]::ThreadLayout($Hwnd) -ne $Hkl -and (Get-Date) -lt $deadline) {
    [void][ImeInput]::PostMessageW($Hwnd, 0x0050 <# WM_INPUTLANGCHANGEREQUEST #>, [IntPtr]::Zero, [IntPtr]$Hkl)
    Start-Sleep -Milliseconds 500
  }
  return [ImeInput]::ThreadLayout($Hwnd) -eq $Hkl
}

# $Steps sent to $Hwnd starting from layout $Start: the window is put on
# $Start, brought to the foreground, and the run counts only if it is still on
# $Start when the keys go (up to three tries). @{ Trail; Problem }.
function LhFrom([IntPtr] $Hwnd, [long] $Start, [string[]] $Steps) {
  $problem = ''
  for ($try = 1; $try -le 3; $try++) {
    if ($problem) { LhInfo "try $($try - 1) not counted: $problem" }
    if (-not (LhSwitchBack $Hwnd $Start)) {
      $problem = "could not be put on $(LhHex $Start) (on $(LhHex ([ImeInput]::ThreadLayout($Hwnd))))"
      continue
    }
    $problem = LhReady $Hwnd
    if ($problem) { continue }
    $trail = LhSend $Hwnd $Steps
    if ($trail[0] -ne (LhHex $Start)) {
      $problem = "started on $($trail[0]), not $(LhHex $Start), after activation"
      continue
    }
    return @{ Trail = $trail; Problem = '' }
  }
  return @{ Trail = @(); Problem = "$problem (3 tries)" }
}

# The checks on the Gesher window $Hwnd ($Plain: a plain Win32 window, or 0;
# Right Alt+Shift is compared with it from the same starting layout).
function LhChecks([IntPtr] $Hwnd, [IntPtr] $Plain) {
  # 1. Left Alt+Shift assigned: Windows' own hotkey and the fallback.
  $scenario = 'Left Alt+Shift assigned'
  [void](LhCase "${scenario}: Alt+Shift selects the next input language, exactly once" $Hwnd $lhChord 1)
  [void](LhCase "${scenario}: Alt+Shift again selects the next one (back, with two), exactly once" $Hwnd $lhChord 1)
  [void](LhCase "${scenario}: Alt+Shift+Tab (Tab while the chord is held) does not switch" $Hwnd $lhTabChord 0)
  # What Right Alt+Shift does depends on the layout (he-IL has AltGr, en-US
  # does not), so both windows are measured from one starting layout, and a
  # run that did not start there (an activation can change the user's input
  # language) is not counted.
  $start = [ImeInput]::ThreadLayout($Hwnd)
  $name = "${scenario}: Right Alt (AltGr)+Shift switches as in a plain Win32 window"
  if ($Plain -eq [IntPtr]::Zero) {
    LhCheck $name $false 'no plain Win32 window to compare with'
  } else {
    $first = ''
    while ($true) {
      $problem = ''
      $seen = "from $(LhHex $start); keys $($lhAltGrChord -join ' '); loaded $(LhLoaded)"
      $plainRun = LhFrom $Plain $start $lhAltGrChord
      # The plain window back on the starting layout while it is still in the
      # foreground, so the shared input language is $start again.
      [void](LhSwitchBack $Plain $start)
      if ($plainRun.Problem) {
        $problem = "plain window: $($plainRun.Problem)"
      } else {
        $gesherRun = LhFrom $Hwnd $start $lhAltGrChord
        $seen += "; plain window $($plainRun.Trail -join ' -> ')"
        if ($gesherRun.Problem) {
          $problem = "Gesher window: $($gesherRun.Problem)"
        } else {
          $seen += ", Gesher window $($gesherRun.Trail -join ' -> ')"
          if (($gesherRun.Trail -join ' ') -cne ($plainRun.Trail -join ' ')) {
            $problem = "the Gesher window switched $($gesherRun.Trail.Count - 1) time(s), the plain window $($plainRun.Trail.Count - 1)"
          }
        }
      }
      if (-not (LhSwitchBack $Hwnd $start)) {
        LhInfo "Gesher window could not be put back on $(LhHex $start); seen $(LhHex ([ImeInput]::ThreadLayout($Hwnd)))"
      }
      if (-not $problem) {
        if ($first) {
          LhCheck $name $true "$seen; passed on retry, first attempt: $first"
          Register-RetriedCheck "language hotkey: $name" $first
        } else {
          LhCheck $name $true $seen
        }
        break
      }
      if (-not $first -and (Use-CheckRetry "language hotkey: $name" "$problem; $seen" '')) {
        $first = "$problem; $seen"
        continue
      }
      LhCheck $name $false "$problem; $seen$(if ($first) { "; the retry failed too, first attempt: $first" })"
      break
    }
  }
  [void](LhCase "${scenario}: Alt held and Shift tapped twice switches twice, as in Windows" $Hwnd $lhShiftTwice 2)

  # 2. No language hotkey: Windows' and the published setting both off.
  $scenario = 'no language hotkey (Toggle 3)'
  LhSetToggle '3'
  $locale = LhDesktopLocale
  LhCheck "${scenario}: gesher-filesystem-host.exe --desktop-locale publishes altShiftInputLanguage=false" ($locale.Complete -and $locale.Value -ceq 'false') $locale.Seen
  LhPublish $locale.Text
  if ($Plain -ne [IntPtr]::Zero) {
    [void](LhCase "${scenario}: a plain Win32 window does not switch on Alt+Shift (Windows read the setting again)" $Plain $lhChord 0)
  }
  [void](LhCase "${scenario}: Alt+Shift does not switch the Gesher window" $Hwnd $lhChord 0)

  # 3. The fallback alone: Windows' hotkey off, as for the protected account,
  #    the desktop user's published setting on.
  $scenario = 'the fallback alone (Windows'' hotkey off, the desktop publication Left Alt+Shift)'
  $fallback = $locale.Text -replace '(?m)^altShiftInputLanguage=[^\n]*$', 'altShiftInputLanguage=true'
  LhPublish $fallback
  [void](LhCase "${scenario}: Alt+Shift selects the next input language, exactly once" $Hwnd $lhChord 1)
  [void](LhCase "${scenario}: Alt+Shift again selects the next one (back, with two), exactly once" $Hwnd $lhChord 1)
  [void](LhCase "${scenario}: Alt+Shift+Tab (Tab while the chord is held) does not switch" $Hwnd $lhTabChord 0)
  [void](LhCase "${scenario}: Right Alt (AltGr)+Shift does not switch" $Hwnd $lhAltGrChord 0)
  [void](LhCase "${scenario}: Alt held and Shift tapped twice switches twice, as in Windows" $Hwnd $lhShiftTwice 2)
  LhPublish $fallback $false
  [void](LhCase "${scenario}: an unready publication (ready=false) disables the fallback" $Hwnd $lhChord 0)
}

$lhHost = Join-Path $Dir 'gesher-filesystem-host.exe'
$lhPublication = Join-Path $env:RUNNER_TEMP "gesher-desktop-resources-$([Guid]::NewGuid().ToString('N'))"
$lhSavedToggle = @{ Exists = Test-Path -LiteralPath $lhToggleKey; Values = @{} }
if ($lhSavedToggle.Exists) {
  $toggle = Get-Item -LiteralPath $lhToggleKey
  foreach ($name in $lhToggleNames) {
    if ($name -in $toggle.GetValueNames()) {
      $lhSavedToggle.Values[$name] = @{ Kind = $toggle.GetValueKind($name); Value = $toggle.GetValue($name, $null, 'DoNotExpandEnvironmentNames') }
    }
  }
}
$lhSavedTogglePrint = LhToggleText
$lhOriginalLayouts = @([LanguageHotkey]::Layouts())
$lhOwnLayout = [LanguageHotkey]::Current()
$lhLoadedByTest = @()
$lhPlain = [IntPtr]::Zero
$lhApp = $null
$lhLog = Join-Path $env:RUNNER_TEMP "language-hotkey-$(Get-Random).log"
$lhReadLog = { Get-Content -Raw $lhLog -ErrorAction SilentlyContinue }.GetNewClosure()
$inputProcs = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match 'ctfmon|TextInput|InputApp|explorer|sihost' } |
  Group-Object ProcessName | ForEach-Object { "$($_.Name) x$($_.Count)" }
LhInfo "$([Environment]::OSVersion.VersionString); input processes: $($inputProcs -join ', '); Toggle before: $lhSavedTogglePrint; layouts before: $(LhLoaded)"
try {
  # Two input languages: en-US and he-IL (no two layouts of one language,
  # which disables the fallback by design).
  foreach ($klid in '00000409', '0000040D') {
    $hkl = [LanguageHotkey]::Load($klid)
    if ($hkl -and $hkl -notin $lhOriginalLayouts -and $hkl -notin $lhLoadedByTest) { $lhLoadedByTest += $hkl }
  }
  $layouts = @([LanguageHotkey]::Layouts())
  $languages = @($layouts | ForEach-Object { $_ -band 0xffff })
  $layoutsOk = $layouts.Count -ge 2 -and 0x0409 -in $languages -and 0x040d -in $languages -and
    @($languages | Sort-Object -Unique).Count -eq $languages.Count
  LhCheck 'the session has en-US and he-IL loaded, one layout per input language' $layoutsOk "loaded $(LhLoaded)"
  $hostOk = Test-Path -LiteralPath $lhHost -PathType Leaf
  if (-not $hostOk) { LhCheck 'gesher-filesystem-host.exe is in the build output' $false $lhHost }
  if ($layoutsOk -and $hostOk) {
    New-Item -ItemType Directory -Path $lhPublication | Out-Null
    LhSetToggle '1'
    $locale = LhDesktopLocale
    LhCheck 'Left Alt+Shift assigned (Toggle 1): gesher-filesystem-host.exe --desktop-locale publishes altShiftInputLanguage=true' ($locale.Complete -and $locale.Value -ceq 'true') $locale.Seen
    LhPublish $locale.Text

    # Windows' own handling, in a window with no Gesher code.
    $lhPlain = [LanguageHotkey]::OpenPlainWindow('Gesher language hotkey: plain Win32 window')
    if ($lhPlain -eq [IntPtr]::Zero) {
      LhCheck 'a plain Win32 window opens' $false ''
    } else {
      [void](LhRecord 'plain Win32 window, Left Alt+Shift assigned, Alt+Shift' $lhPlain $lhChord)
      [void](LhRecord 'plain Win32 window, Left Alt+Shift assigned, Right Alt+Shift' $lhPlain $lhAltGrChord)
      [void](LhRecord 'plain Win32 window, Left Alt+Shift assigned, Alt held and Shift tapped twice' $lhPlain $lhShiftTwice)
      [void](LhRecord 'plain Win32 window, Left Alt+Shift assigned, Alt released before Shift' $lhPlain @('LAlt+', 'LShift+', 'LAlt-', 'LShift-'))
      [void](LhRecord 'plain Win32 window, Left Alt+Shift assigned, Shift held and Alt tapped twice' $lhPlain @('LShift+', 'LAlt+', 'LAlt-', 'LAlt+', 'LAlt-', 'LShift-'))
    }

    # imeapp.apk in a single process, its window reading the publication.
    $arguments = @($dvmLang) + @('com.gesher.app.Main', '--window', '--display', '400x600@160', (NoDrive "$Dir/imeapp.apk"))
    $quoted = ($arguments | ForEach-Object { if ($_ -match '[\s"]') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $psi = [Diagnostics.ProcessStartInfo]::new('cmd.exe', "/d /s /c `"`"$Dir/dalvikvm.exe`" $quoted > `"$lhLog`" 2>&1`"")
    $psi.Environment['GESHER_TRACE_FAULTS'] = '1'
    $psi.Environment['GESHER_DESKTOP_RESOURCES'] = $lhPublication
    $psi.UseShellExecute = $false
    $lhApp = [Diagnostics.Process]::Start($psi)
    $hwnd = [IntPtr]::Zero
    $deadline = (Get-Date).AddSeconds(400)
    while ((Get-Date) -lt $deadline -and -not $lhApp.HasExited) {
      $m = [regex]::Match("$(& $lhReadLog)", 'first frame drawn \((\d+) presented\), \w+, hwnd 0x([0-9a-f]+)')
      if ($m.Success) { $hwnd = [IntPtr][Convert]::ToInt64($m.Groups[2].Value, 16); break }
      Start-Sleep -Milliseconds 250
    }
    if ($hwnd -eq [IntPtr]::Zero) {
      LhCheck 'imeapp.apk''s window (with a desktop publication) is drawn' $false 'no first frame'
    } else {
      Start-Sleep -Seconds 2
      $fg = [ImeInput]::Foreground($hwnd)
      LhCheck 'imeapp.apk''s window is the foreground window (SendInput reaches it)' $fg ''
      if ($fg) {
        if (-not (WaitForLog $lhReadLog 'ImeActivity imm:' 60)) { Write-Host 'INFO  language hotkey: imeapp did not report its input method' }
        $start = [ImeInput]::ThreadLayout($hwnd)
        try {
          LhChecks $hwnd $lhPlain
        } finally {
          $back = LhSwitchBack $hwnd $start
          if (-not $back) { Write-Host "INFO  language hotkey: the window stayed on $(LhHex ([ImeInput]::ThreadLayout($hwnd))), not $(LhHex $start)" }
        }
      }
      [void][GesherWin32]::PostMessageW($hwnd, 0x0010 <# WM_CLOSE #>, [IntPtr]::Zero, [IntPtr]::Zero)
    }
    $problems = @()
    if (-not $lhApp.WaitForExit(120000)) { $lhApp.Kill($true); $lhApp.WaitForExit(); $problems += 'did not exit after WM_CLOSE' }
    elseif ($lhApp.ExitCode -ne 0) { $problems += ('exit 0x{0:X8}' -f $lhApp.ExitCode) }
    $text = "$(& $lhReadLog)"
    foreach ($want in 'ImeActivity onResume', 'window "Gesher IME test" added', 'closed by the user', 'gesher-app: done') {
      if (-not $text.Contains($want)) { $problems += "missing '$want'" }
    }
    LhCheck 'imeapp.apk runs with a desktop publication, its window closes with WM_CLOSE' (-not $problems) ($problems -join '; ')
    if ($script:lhFailed) {
      ($text -split "`n" | Select-String -Pattern '(gesher-ime|gesher-app: window|ImeActivity|Exception|FATAL| at )') | Select-Object -Last 80 | Out-Host
    }
  }
} finally {
  if ($lhApp -and -not $lhApp.HasExited) { $lhApp.Kill($true); [void]$lhApp.WaitForExit(30000) }
  if ($lhPlain -ne [IntPtr]::Zero -and -not [LanguageHotkey]::ClosePlainWindow($lhPlain)) {
    Write-Host 'INFO  language hotkey: the plain window''s thread did not end'
  }
  [void][LanguageHotkey]::ReleaseHeld()
  # Toggle as it was, and Windows told.
  if (-not $lhSavedToggle.Exists) {
    Remove-Item -LiteralPath $lhToggleKey -Recurse -ErrorAction SilentlyContinue
  } else {
    if (-not (Test-Path -LiteralPath $lhToggleKey)) { New-Item -Path $lhToggleKey | Out-Null }
    foreach ($name in $lhToggleNames) {
      if ($lhSavedToggle.Values.ContainsKey($name)) {
        New-ItemProperty -LiteralPath $lhToggleKey -Name $name -PropertyType $lhSavedToggle.Values[$name].Kind -Value $lhSavedToggle.Values[$name].Value -Force | Out-Null
      } else {
        Remove-ItemProperty -LiteralPath $lhToggleKey -Name $name -ErrorAction SilentlyContinue
      }
    }
  }
  [void][LanguageHotkey]::RefreshToggle()
  # The layouts this track loaded unloaded again (35-ime.ps1 and the locale
  # tracks see the session as it was).
  [void][LanguageHotkey]::Activate($lhOwnLayout)
  foreach ($hkl in $lhLoadedByTest) {
    if (-not [LanguageHotkey]::Unload($hkl)) { Write-Host "INFO  language hotkey: UnloadKeyboardLayout($(LhHex $hkl)) failed" }
  }
  $after = @([LanguageHotkey]::Layouts())
  $restored = -not (Compare-Object @($lhOriginalLayouts | ForEach-Object { LhHex $_ }) @($after | ForEach-Object { LhHex $_ }))
  $toggleNow = LhToggleText
  LhCheck 'the session''s loaded layouts and the Toggle setting are restored' ($restored -and $toggleNow -ceq $lhSavedTogglePrint) "layouts $(LhLoaded) (before $(($lhOriginalLayouts | ForEach-Object { LhHex $_ }) -join ' ')); Toggle $toggleNow (before $lhSavedTogglePrint)"
  if (Test-Path -LiteralPath $lhPublication) { Remove-Item -LiteralPath $lhPublication -Recurse -Force -ErrorAction SilentlyContinue }
  if ($env:GITHUB_STEP_SUMMARY -and $script:lhSummary.Count) {
    $summary = @('### Alt+Shift input-language diagnostics (recorded, not checked)', '```') + @($script:lhSummary) + @('```')
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value $summary
  }
}
