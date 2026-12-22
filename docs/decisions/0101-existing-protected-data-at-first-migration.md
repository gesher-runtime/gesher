# 0101: Existing protected data at the first desktop-data migration

Status: decided by the maintainer, 2026-12-22 (#900, #892).

## Context

The protected runtime (0.4 and later) keeps each desktop user's Android data
in `%ProgramData%\Gesher Protected Android\<SID>\desktop-<profile hash>\data`.
The first protected start copies the old desktop data folder
(`%LOCALAPPDATA%\Gesher\data`) into it (`MigratePrivateData`,
`compat/usb_storage/private_data_migration.cc`). A journal in the broker's
`installation-state\<SID>\desktop-<profile hash>` directory, named after both
paths, makes every phase recoverable. Once complete, the journal is the receipt
that lets later starts use the protected folder.

A start with no journal that finds the protected folder already there cannot
tell where it came from. Until 0.4.3 it failed closed with
`ERROR_ALREADY_EXISTS` at `data.private-migration.source-authorization` when
the old folder existed too, and at `data.private-migration.empty-intent` when
it did not. The code's rule was that existing data without a completed
receipt "stays ambiguous and fails closed; it is never silently adopted or
replaced". Users who reached the first case (#900, #892) could not start the
device or install anything, and the stage named the wrong step.

## Decision

The fail-closed rule stays for data: Gesher never overwrites or merges a
protected folder that holds anything, and adopts one as it is only when the
user chose it or nothing else could be meant. A fresh start (no journal, or an
empty one) that finds the protected folder decides as follows, before it stops
anything or writes anything but the journal:

1. **The user chose to keep exactly this folder** (a receipt, below): the
   folder is kept as it is, whether or not an old folder exists. Commands
   Gesher runs itself (the Explorer extension's APK actions, protected
   launches) create `%LOCALAPPDATA%\Gesher\data` again after the helper moved
   it, so the receipt is honoured with the old folder present too. The start
   commits the completed journal (`data.private-migration.kept-target`,
   `kept-commit`) and leaves the old folder untouched; later starts read only
   the journal.
2. **The old folder holds no files at all**: only directories, or none, and no
   extended attribute or alternate stream on any of them (a file, a link or
   anything unreadable counts as data). This is what an earlier completed
   migration leaves behind, and there is nothing to choose: the protected
   folder is kept as in 1 (`data.private-migration.legacy-empty`,
   `kept-commit`). The empty tree is left where it is: removing or moving it
   would be the broker writing in a folder the desktop user controls, for no
   gain, and with a completed journal no later start looks at it again.
3. **Empty protected folder.** A protected folder with no child, extended
   attribute or alternate stream, whose owner and permissions pass the check
   every published target passes and that is not EFS-encrypted (everything
   created in it would be encrypted for its creator; refused at
   `data.private-migration.target-existing-encrypted` with
   `ERROR_FILE_ENCRYPTED`), holds nothing to lose. It is adopted and sealed
   with the private descriptor (owner, protected DACL and integrity label, as a
   stage is created) before anything is copied into it:
   - with an old folder that holds files, its identity enters the journal with
     the source inventory (phase one), is checked again after the old
     runtime's processes are stopped, and the copy goes into it in place. That
     is the recovery path a generation renamed into place before phase three
     already uses, so a crash during the copy is recovered by copying again
     into the same directory. Another directory under that name is refused
     (`ERROR_NOT_SAME_OBJECT`); an adopted directory that disappeared leaves
     the journal before the ordinary stage directory is created. Older journals
     hold a zero identity there and behave as before; an older Gesher resuming
     a new journal copies into the existing folder, as it already did;
   - without an old folder, it becomes the empty start's target, as a folder
     the start creates itself would.
4. **Protected folder with data, old folder with files, no receipt.** The
   migration fails before it stops anything or writes anything, at the distinct
   stage `data.private-migration.target-conflict` with `ERROR_ALREADY_EXISTS`.
   The user decides in the Control Center (**Choose data…**):

   - **Keep current data.** The protected data stays in use. The elevated
     helper writes a `data-migration-keep-protected` receipt that names the
     protected folder by volume and file identity (only SYSTEM or
     Administrators can have written it, or the start fails at
     `data.private-migration.kept-receipt`), then moves the old desktop data
     folder into `%LOCALAPPDATA%\Gesher\data-conflict-backup\<time>-keep-protected-<id>\legacy-data`:
     the same volume, inside the user's own profile, created with the
     permissions it inherits from the user's Gesher folder, so the user can
     open it or move it back without an administrator. The moved folder keeps
     its own permissions.
   - **Import older data.** The helper removes any earlier keep receipt (if it
     cannot, nothing moves), then moves the protected folder into
     `installation-state\<SID>\desktop-<profile hash>\data-conflict-recovery`
     under the broker's installation directory. That folder is created for
     SYSTEM and Administrators only, so only they can list it; the moved
     protected folder keeps its own permissions, so the protected data never
     becomes readable by the desktop user. The next start migrates the old
     desktop data as a first start, with its own recovery archive of the
     originals.

   A protected folder with data and no old folder (and no receipt) still
   fails at `data.private-migration.empty-intent` with `ERROR_ALREADY_EXISTS`:
   there is only one copy, and whether to adopt it unseen is a separate
   decision.

The helper is the installed `gesher-resolve-data-conflict.ps1`. Following the
**Repair permissions…** action (#916), the Control Center passes only the
desktop user's SID, read before elevation, and the answer. The Control Center
cannot read the startup record, so it offers **Choose data…** for every start
that fails with exit code 183 and words the offer as a condition ("If Gesher
found two copies of its data…"); the helper decides. A distinct exit code for
the conflict alone was not added: the code a start returns is the broker's
Win32 status, recorded in the same startup record, and `ERROR_ALREADY_EXISTS`
is what this stage reports. The helper refuses before any change when:

- the broker's last startup record is not exactly this conflict
  (`protected-startup.log` is machine-wide), or a non-empty
  `data-migration-*.journal` exists in this user's
  `installation-state\<SID>\desktop-<profile hash>`: the account has begun
  or finished a migration, so it has no first-migration conflict (exit 10);
- the old folder is not inside the profile Windows lists for the SID in
  `HKLM\...\ProfileList` (the `Local AppData` shell folder setting it is
  read from is the user's own), or it or its `Gesher` parent is owned by
  anyone other than the desktop user, or SYSTEM for a remnant an earlier
  migration sealed (exit 11);
- a path component is a link or the folder to move is on another volume than
  its destination (exit 12).

It pins every path component without following links. The folder that is not
used is moved, never deleted, whole and by a rename relative to a pinned
directory, into a new `<time>-<choice>-<id>` folder. A `choice.txt` record is
written there before the move and completed after it. The receipt is written
before the old folder moves, so a failure in between leaves the old folder in
place; a failed move removes the receipt again, and the record says whether
that worked. The move is verified by identity: the moved folder is at its
destination, and nothing with its identity is left under the old name (a new
folder Gesher created there since is another folder).

## Consequences

- A start never loses or overwrites data to resolve the ambiguity; the user
  makes the one decision Gesher cannot, and the other copy stays recoverable:
  older data by the user, protected data by an administrator.
- An existing empty protected folder, or an old folder with no files, no
  longer blocks the first start.
- The helper handles the default desktop profile only. A conflict in another
  profile is still reported by its stage; its helper call reports
  "not applicable" unless the default profile has the same conflict.
- Import older data needs the protected data folder and the broker's
  installation directory on the same volume (both normally on the Windows
  drive); otherwise the helper refuses and changes nothing. Keep current data
  moves within the user's Gesher folder; uninstalling Gesher removes that
  backup with the rest of `%LOCALAPPDATA%\Gesher`, as it would have removed
  the old data folder itself.
- Full end-to-end migration with distinct desktop and private identities
  remains installed QA; the native tests cover each new primitive and the
  in-place recovery, and the shell tests cover the helper's moves in fixtures.
- Logging and the helper's exit codes: `docs/logging.md`, "Two copies of the
  data".
