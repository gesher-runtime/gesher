# Permission Center

The Control Center's App info dialog is the host-side permission management surface. It now combines two distinct Android Settings concepts in one place:

- **App permissions**: the permissions declared by the selected installed package, with the effective grant state. Dangerous runtime permissions are editable; normal, signature, privileged, system-fixed and otherwise non-changeable entries are shown as read-only.
- **Special app access**: the existing app-op and Settings-backed switches (display over other apps, install unknown apps, modify system settings, usage access, all files access and battery optimization exemption).

## Runtime permission protocol

The Windows Control Center invokes the private host command:

```text
gesher-app runtime-permissions PACKAGE
gesher-app runtime-permissions PACKAGE PERMISSION allow|deny
```

The command is routed only through the existing private-device launcher. Its Binder service transactions are restricted to the authenticated system/host caller. The system server validates that the package is installed, not being removed, and actually requests the permission. The query returns the effective state and permission flags; names and group identifiers are UTF-8 Base64 fields so tabs and non-ASCII data cannot corrupt the line protocol.

A change is tied to the exact installed APK generation. It uses the permission policy's Settings-style user-decision path, preserving permission flags, invalidating framework permission caches, updating storage policy when relevant, and notifying the system of a revocation. Package replacement/removal races are refused. System-fixed and policy-fixed permissions are not exposed as editable switches.

## Scope and limitations

This first increment is intentionally **per app**, following Android Settings > Apps > App info > Permissions. It does not claim to implement the complete Android Permission Manager's reverse index (permission category > all apps), a Privacy Dashboard/access-history view, or a universal switch for every permission. Normal/install-time and signature/privileged permissions are informational because changing them through a generic runtime toggle would misrepresent Android's permission model.

Runtime permissions are listed under their Android logical group where one is defined, but the current control changes the individual requested permission. Special app access remains a separate category within the same dialog because its policy and backing state differ from runtime grants.

## Verification

- `tests/windows/shell/ControlPanelRuntimePermissionChecks.ps1` checks the host protocol parser, UTF-8 Base64 decoding, editable/read-only distinction, and source wiring.
- The Java service and launcher are covered by the repository's normal Android service and Java build tracks.
- The existing `ControlPanelSpecialAccessChecks.ps1` continues to cover the special-access controls.
