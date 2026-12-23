# Closing issues with no activity

`inactive-issues.yml` closes every open issue that has had no activity for 30
days. `inactive-issues.js` holds the rules and `inactive-issues.test.js` their
cases.

## What counts as inactive

An open issue (never a pull request) whose `updated_at` is more than 30 days
before the run. GitHub moves `updated_at` on a new or edited comment, an edit
of the title or body, a label, assignee or milestone change, and on closing or
reopening. Reactions do not move it, so an issue that only received reactions
is closed.

An issue labeled `keep-open` is never closed for inactivity, however old its
last activity (for example an epic, a long-running task, or a report waiting
on a planned fix). Removing the label makes it eligible again. There are no
exempt authors or pinned issues.

## What the bot does

For each such issue, as `gesher-runtime-automation[bot]` (the token of the
repository's GitHub App, the same App and secret as `cla.yml` and
`automerge.yml`, limited to Issues: write on this repository):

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

## When it runs

- Daily at 03:41 UTC, closing issues.
- Manually (Actions → inactive-issues → Run workflow). `dry_run` is ticked by
  default: the run only lists the issues it would close, in the log and the
  run summary. Untick it to close them.

A real run fails before any request if the token is not the App's.
