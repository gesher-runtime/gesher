'use strict';

// Closes open issues with no activity for INACTIVE_DAYS days as not planned,
// after a short English comment that explains how to report the problem again.
// Pull requests are never touched here; inactive-drafts.js handles draft pull
// requests. See inactive-issues.md.

const APP_SLUG = 'gesher-runtime-automation';
const INACTIVE_DAYS = 30;
const DAY_MS = 24 * 60 * 60 * 1000;
// Marks the bot's notice, so a run that commented but failed to close does
// not comment a second time.
const MARKER = '<!-- gesher-inactive-close-v1 -->';
// Pause between issues so a first sweep over many old issues stays well under
// GitHub's secondary rate limit for content-creating requests.
const PAUSE_MS = 1500;
// An issue carrying this label is never closed for inactivity (a long-running
// task, an epic, or a report that is waiting on a fix).
const EXEMPT_LABEL = 'keep-open';

function closeNotice({owner, repo}) {
  return [
    MARKER,
    `This issue has had no activity for ${INACTIVE_DAYS} days, so it is being closed as no longer relevant.`,
    '',
    `If the problem still happens with the [latest Gesher release](https://github.com/${owner}/${repo}/releases/latest), ` +
      'please open a new issue (or comment here and we will reopen this one) with your Gesher version and fresh ' +
      'diagnostics.',
  ].join('\n');
}

// Issues whose last activity is strictly before the cutoff are inactive.
function cutoffFor(now, days = INACTIVE_DAYS) {
  return new Date(now.getTime() - days * DAY_MS);
}

function isExempt(issue) {
  return (issue.labels || []).some((label) =>
    String(typeof label === 'string' ? label : label?.name || '').toLowerCase() === EXEMPT_LABEL);
}

// GitHub moves updated_at on comments, edits, label/assignee/milestone
// changes, closing and reopening. Reactions do not count as activity.
function isInactive(issue, cutoff) {
  return !issue.pull_request && issue.state === 'open' && !isExempt(issue) &&
    Number.isFinite(Date.parse(issue.updated_at)) && Date.parse(issue.updated_at) < cutoff.getTime();
}

// The bot's notice can be reused only when it is the latest comment and
// nothing happened on the issue after it: a reopen, edit or label change moves
// updated_at (GitHub clears closed_at when an issue is reopened).
const REUSE_SLACK_MS = 60 * 1000;
function needsNotice(issue, comments, botLogin, marker = MARKER) {
  const last = comments[comments.length - 1];
  if (!last || !String(last.body || '').includes(marker) || last.user?.login !== botLogin) return true;
  return !(Date.parse(issue.updated_at) - Date.parse(last.created_at) <= REUSE_SLACK_MS);
}

async function findCandidates(github, repo, cutoff) {
  const candidates = [];
  // Oldest activity first, so listing stops at the first active issue.
  const pages = github.paginate.iterator(github.rest.issues.listForRepo,
    {...repo, state: 'open', sort: 'updated', direction: 'asc', per_page: 100});
  for await (const {data} of pages) {
    for (const issue of data) {
      if (Date.parse(issue.updated_at) >= cutoff.getTime()) return candidates;
      if (isInactive(issue, cutoff)) candidates.push(issue);
    }
  }
  return candidates;
}

const defaultSleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function run({github, context, core, dryRun, appSlug = '', now = new Date(), sleep = defaultSleep}) {
  // A real run acts only as the repository's own App; a dry run only reads.
  if (!dryRun && appSlug !== APP_SLUG) throw new Error('Unexpected GitHub App for closing inactive issues');
  const repo = {owner: context.repo.owner, repo: context.repo.repo};
  const botLogin = `${APP_SLUG}[bot]`;
  const cutoff = cutoffFor(now);
  const candidates = await findCandidates(github, repo, cutoff);
  core.info(`${candidates.length} open issue(s) with no activity since ${cutoff.toISOString()}` +
    `${dryRun ? ' (dry run: nothing is changed)' : ''}.`);

  const closed = [];
  const failed = [];
  for (const [index, listed] of candidates.entries()) {
    // Issue titles and bodies are never logged: they are untrusted text.
    const number = listed.number;
    try {
      // Reread: a comment or edit since the listing keeps the issue open.
      const {data: issue} = await github.rest.issues.get({...repo, issue_number: number});
      if (!isInactive(issue, cutoff)) {
        core.info(`Kept #${number}: it changed after the listing${isExempt(issue) ? ` (labeled ${EXEMPT_LABEL})` : ''}.`);
        continue;
      }
      if (dryRun) {
        core.info(`Would close #${number} (last activity ${issue.updated_at}).`);
        closed.push(number);
        continue;
      }
      const comments = issue.comments > 0
        ? await github.paginate(github.rest.issues.listComments, {...repo, issue_number: number, per_page: 100})
        : [];
      if (needsNotice(issue, comments, botLogin)) {
        await github.rest.issues.createComment({...repo, issue_number: number, body: closeNotice(repo)});
      }
      // The notice moved updated_at, so an issue left open here would not be
      // listed again for 30 days: retry the close once in this run.
      const close = () => github.rest.issues.update({...repo, issue_number: number, state: 'closed', state_reason: 'not_planned'});
      try { await close(); } catch (error) { await sleep(PAUSE_MS * 2); await close(); }
      core.info(`Closed #${number} as not planned (last activity ${issue.updated_at}).`);
      closed.push(number);
    } catch (error) {
      // Report only the status: a request error can echo the issue's text.
      core.warning(`Could not close #${number}: ${error.status ? `GitHub API returned ${Number(error.status)}`
        : error.name}.`);
      failed.push(number);
    }
    if (!dryRun && index < candidates.length - 1) await sleep(PAUSE_MS);
  }

  if (core.summary) {
    const verb = dryRun ? 'Would close' : 'Closed';
    await core.summary.addHeading(`Inactive issues: ${verb.toLowerCase()} ${closed.length}`, 3)
      .addRaw(`${verb}: ${closed.length ? closed.map((n) => `#${n}`).join(', ') : 'none'}`, true)
      .addRaw(failed.length ? `Failed: ${failed.map((n) => `#${n}`).join(', ')}` : '', true)
      .write();
  }
  core.setOutput('closed', closed.join(','));
  if (failed.length) core.setFailed(`Could not close ${failed.length} issue(s): ${failed.map((n) => `#${n}`).join(', ')}.`);
  return {cutoff, closed, failed};
}

module.exports = {
  APP_SLUG, INACTIVE_DAYS, MARKER, PAUSE_MS, EXEMPT_LABEL, closeNotice, cutoffFor, isExempt, isInactive, needsNotice, findCandidates, run,
};
