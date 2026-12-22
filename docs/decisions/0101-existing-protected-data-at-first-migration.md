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

The fail-closed rule stays for data: Gesher never overwrites, merges or
silently adopts a protected folder that holds anything. Two cases change.

1. **Empty protected folder, old folder present.** A protected folder with no
   child, extended attribute or alternate stream, whose owner and permissions
   pass the check every published target passes, holds nothing to lose. The
   migration adopts it: its identity enters the journal with the source
   inventory (phase one), is checked again after the old runtime's processes
   are stopped, and the copy goes into it in place. That is the recovery path
   a generation renamed into place before phase three already uses, so a crash
   during the copy is recovered by copying again into the same directory.
   Another directory under that name is refused (`ERROR_NOT_SAME_OBJECT`); an
   adopted directory that disappeared leaves the journal before the ordinary
   stage directory is created. Older journals hold a zero identity there and
   behave as before; an older Gesher resuming a new journal copies into the
   existing folder, as it already did.

2. **Protected folder with data, old folder present.** The migration fails
   before it stops anything or writes anything, at the distinct stage
   `data.private-migration.target-conflict` with `ERROR_ALREADY_EXISTS`. The
   user decides in the Control Center (**Choose data…**, offered when **Start
   Device** fails with exit code 183):

   - **Keep current data.** The protected data stays in use. The elevated
     helper writes a `data-migration-keep-protected` receipt that names the
     protected folder by volume and file identity, then moves the old desktop
     data folder into a recovery folder. A later start with no journal and no
     old folder adopts the existing protected folder only when such a receipt
     names exactly it and only SYSTEM or Administrators could have written it.
     It then commits the same completed journal an empty start commits.
     Without such a receipt the behaviour is unchanged (`empty-intent`,
     `ERROR_ALREADY_EXISTS`).
   - **Import older data.** The helper moves the protected folder into a
     recovery folder; the next start migrates the old desktop data as a first
     start, with its own recovery archive of the originals.

   The helper is the installed `gesher-resolve-data-conflict.ps1`. Following
   the **Repair permissions…** action (#916), the Control Center passes only
   the desktop user's SID, read before elevation, and the answer. The helper
   continues only when the broker's last startup record is exactly this
   conflict. It pins every path component without following links and refuses
   before any change on anything unexpected. The folder that is not used is
   moved, never deleted, whole and by a rename relative to a pinned directory,
   into a new `<time>-<choice>-<id>` folder under
   `installation-state\<SID>\desktop-<profile hash>\data-conflict-recovery`,
   which only SYSTEM and Administrators can open. A
   `choice.txt` record is written there before the move and completed after it.
   The receipt is written before the old folder moves, so a failure in between
   leaves the old folder in place and the next start reports the conflict
   again; a failed move removes the receipt.

The conflict case without an old folder (`empty-intent`) is not offered a
choice here: there is only one copy of the data, and whether to adopt it is a
separate decision.

## Consequences

- A start never loses or overwrites data to resolve the ambiguity; the user
  makes the one decision Gesher cannot, and the other copy stays recoverable
  by an administrator.
- An existing empty protected folder no longer blocks the first migration.
- The helper handles the default desktop profile only. A conflict in another
  profile is still reported by its stage; its helper call reports
  "not applicable" unless the default profile has the same conflict.
- The recovery folder needs the old desktop data folder and the broker's
  installation directory on the same volume (both normally on the Windows
  drive); otherwise the helper refuses and changes nothing.
- Full end-to-end migration with distinct desktop and private identities
  remains installed QA; the native tests cover each new primitive and the
  in-place recovery, and the shell tests cover the helper's moves in fixtures.
- Logging and the helper's exit codes: `docs/logging.md`, "Two copies of the
  data".
