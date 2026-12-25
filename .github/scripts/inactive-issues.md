# Closing issues with no activity

`inactive-issues.yml` closes every open issue that has had no activity for 30
days, and every open **draft** pull request that has had no activity for 45
days. `inactive-issues.js` and `inactive-drafts.js` hold the rules, and
`inactive-issues.test.js` and `inactive-drafts.test.js` their cases
(`inactive-keep-open-cases.js` holds the shared `keep-open` fixtures).

## What counts as inactive

An open issue (never a pull request) whose `updated_at` is more than 30 days
before the run. GitHub moves `updated_at` on a new or edited comment, an edit
of the title or body, a label, assignee or milestone change, and on closing or
reopening. Reactions do not move it, so an issue that only received reactions
is closed.

An issue labeled `keep-open` is never closed for inactivity, however old its
last activity (for example an epic, a long-running task, or a report waiting
on a planned fix), **as long as someone with write access applied the label**.
Removing the label makes it eligible again. There are no exempt authors or
pinned issues.

### Who can keep an item open

The label protects an issue or draft pull request only when a maintainer put
it there. For a stale item that carries `keep-open`, the bot reads the item's
events and takes the most recent `labeled` event for `keep-open`:

- Its actor's **current** repository role must be admin, maintain or write
  (`repos.getCollaboratorPermissionLevel`; a custom organization role counts
  by its base permission). Triage and read do not protect: triage can label
  without write access. A maintainer who later loses write access no longer
  protects the items they labeled.
- A label that came with the item when it was opened (from an issue template
  or a link with preset labels) is a `labeled` event by the opener, and is
  judged the same way: it protects only if the opener has write access.
- A label applied by a bot (`gesher-runtime-automation[bot]` or any other)
  never protects. No workflow applies `keep-open` automatically, so a bot
  label is not a maintainer's decision.
- The latest event wins: an item labeled by a reporter and then relabeled by
  a maintainer is protected; the reverse is not.
- When a label does not protect, the item is handled like any other stale
  item (comment, then close), and the log says whose label was ignored.

If the events cannot be read, no `labeled` event is found, or the permission
lookup fails or returns no permission, the bot does **not** comment on or close the item in that run: it
logs a warning, lists it as skipped in the run summary, and tries again on the
next run. A skip does not fail the run.

These reads use the same App token. Reading issue events is covered by Issues
and Pull requests access, and reading a user's repository permission needs
only Metadata: read, which every App installation token has; no permission
was added for them.

## What the bot does

For each such issue, as `gesher-runtime-automation[bot]` (the token of the
repository's GitHub App, the same App and secret as `cla.yml` and
`automerge.yml`, limited to Issues: write and Pull requests: write on this
repository):

1. Rereads the issue and leaves it open if it changed since the listing.
2. Posts this comment (the first line is a hidden marker):

   > This issue has had no activity for 30 days, so it is being closed as no
   > longer relevant.
   >
   > If the problem still happens with the [latest Gesher release](https://github.com/gesher-runtime/gesher/releases/latest),
   > please open a new issue (or comment here and we will reopen this one)
   > with your Gesher version and fresh diagnostics.

3. Closes the issue as **not planned**.

An author without write access can generally reopen only an issue they
closed themselves, not one the bot closed, which is why the comment asks for a
new issue or a comment.

A close that fails right after the comment is retried once in the same run.
If it still fails, the run fails and the issue stays open with the comment;
the comment moved its last activity, so it is listed again only after another
30 days and then closed without a second comment, as long as nothing happened
on it after the comment. An issue that is reopened and goes quiet again gets a
new comment. Titles and bodies are never written to the log; failures report
only the API status, and the run fails after trying every issue. Issues are handled one at a time with a
short pause, so a first sweep over many old issues stays under GitHub's rate
limits.

## Draft pull requests

The same sweep then closes open draft pull requests (`draft: true`) whose
`updated_at` is more than 45 days before the run. A pull request that is ready
for review is never touched, however old. The rules mirror issues:

- **Activity** is `updated_at`, as for issues. GitHub moves it on a pushed
  commit or force-push, a new or edited comment, review or review comment, an
  edit of the title or body, a label, assignee, reviewer or milestone change,
  marking the pull request draft or ready, and closing or reopening. Reactions,
  CI runs, commit statuses and cross-references from other issues or pull
  requests do not move it. As for issues, a comment or label change by a bot
  counts too; in practice bots rarely touch drafts (the CLA check skips
  drafts, and the automerge bot acts only on labeled pull requests).
- A draft labeled `keep-open` is never closed, with the same rule on who
  applied the label as for issues. There are no exempt authors.
- The bot rereads the pull request first and keeps it if it changed or was
  marked ready since the listing, then checks `keep-open` as above.
- It posts this comment (the first line is a hidden marker, different from the
  issue marker), then closes the pull request:

  > This draft pull request has had no activity for 45 days, so it is being
  > closed. Its branch is kept.
  >
  > If you still plan to finish it, comment here and we will reopen it, or
  > open a new pull request from the same branch.

- Closing never deletes the head branch. There is no separate earlier warning,
  as for issues: the comment and the close come in the same run.
- Right before closing, and again before the retry, the bot rereads the pull
  request. If it is no longer open, or no longer a draft (marked ready after
  the comment), it is left alone and logged as `Kept #N: no longer open` or
  `Kept #N: marked ready`.
- A failed close is retried once; the comment is not repeated on a later run
  unless something happened after it. Titles are never logged.

The App token for this step also has Pull requests: write, which closing a
pull request needs. The draft step runs even when an issue close failed.

## When it runs

- Daily at 03:41 UTC, closing issues and draft pull requests.
- Manually (Actions → inactive-issues → Run workflow). `dry_run` is ticked by
  default: the run only lists the issues and draft pull requests it would
  close, in the log and the run summary. Untick it to close them.

A real run fails before any request if the token is not the App's.
