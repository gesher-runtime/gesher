'use strict';

// Closes open DRAFT pull requests with no activity for INACTIVE_DAYS days,
// after a short English comment, keeping their branches. Pull requests that
// are ready for review are never touched. Issues are handled by
// inactive-issues.js with the same keep-open exemption, notice handling and
// dry run. See inactive-issues.md.

const {APP_SLUG, PAUSE_MS, EXEMPT_LABEL, cutoffFor, needsNotice, checkKeepOpen} = require('./inactive-issues.js');

const INACTIVE_DAYS = 45;
// Marks the bot's notice on a draft, so a run that commented but failed to
// close does not comment a second time.
const MARKER = '<!-- gesher-inactive-draft-close-v1 -->';

function closeNotice() {
  return [
    MARKER,
    `This draft pull request has had no activity for ${INACTIVE_DAYS} days, so it is being closed. ` +
      'Its branch is kept.',
    '',
    'If you still plan to finish it, comment here and we will reopen it, or open a new pull request from the ' +
      'same branch.',
  ].join('\n');
}

// Like issues, activity is the pull request's updated_at. GitHub moves it on a
// pushed commit or force-push, a new or edited comment, review or review
// comment, an edit of the title or body, a label, assignee, reviewer or
// milestone change, marking it draft or ready, and closing or reopening.
// Reactions, CI runs, commit statuses and cross-references from other issues
// do not move it. keep-open is checked separately, against who applied it.
function isInactiveDraft(pr, cutoff) {
  return pr.state === 'open' && pr.draft === true &&
    Number.isFinite(Date.parse(pr.updated_at)) && Date.parse(pr.updated_at) < cutoff.getTime();
}

async function findCandidates(github, repo, cutoff) {
  const candidates = [];
  // Oldest activity first, so listing stops at the first active pull request.
  const pages = github.paginate.iterator(github.rest.pulls.list,
    {...repo, state: 'open', sort: 'updated', direction: 'asc', per_page: 100});
  for await (const {data} of pages) {
    for (const pr of data) {
      if (Date.parse(pr.updated_at) >= cutoff.getTime()) return candidates;
      if (isInactiveDraft(pr, cutoff)) candidates.push(pr);
    }
  }
  return candidates;
}

const defaultSleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function run({github, context, core, dryRun, appSlug = '', now = new Date(), sleep = defaultSleep}) {
  // A real run acts only as the repository's own App; a dry run only reads.
  if (!dryRun && appSlug !== APP_SLUG) throw new Error('Unexpected GitHub App for closing inactive draft pull requests');
  const repo = {owner: context.repo.owner, repo: context.repo.repo};
  const botLogin = `${APP_SLUG}[bot]`;
  const cutoff = cutoffFor(now, INACTIVE_DAYS);
  const candidates = await findCandidates(github, repo, cutoff);
  core.info(`${candidates.length} open draft pull request(s) with no activity since ${cutoff.toISOString()}` +
    `${dryRun ? ' (dry run: nothing is changed)' : ''}.`);

  const closed = [];
  const failed = [];
  const skipped = [];
  const roles = new Map();
  for (const [index, listed] of candidates.entries()) {
    // Titles and bodies are never logged: they are untrusted text.
    const number = listed.number;
    try {
      // Reread: a push, comment, review, label or ready-for-review since the
      // listing keeps the pull request open.
      const {data: pr} = await github.rest.pulls.get({...repo, pull_number: number});
      if (!isInactiveDraft(pr, cutoff)) {
        core.info(`Kept #${number}: it changed after the listing${pr.draft !== true ? ' (no longer a draft)' : ''}.`);
        continue;
      }
      const keep = await checkKeepOpen({github, repo, core, item: pr, kind: 'draft ', roles});
      if (keep === 'kept') continue;
      if (keep === 'skipped') { skipped.push(number); continue; }
      if (dryRun) {
        core.info(`Would close draft #${number} (last activity ${pr.updated_at}).`);
        closed.push(number);
        continue;
      }
      const comments = pr.comments > 0
        ? await github.paginate(github.rest.issues.listComments, {...repo, issue_number: number, per_page: 100})
        : [];
      if (needsNotice(pr, comments, botLogin, MARKER)) {
        await github.rest.issues.createComment({...repo, issue_number: number, body: closeNotice()});
      }
      // Closing never deletes the head branch. The notice moved updated_at, so
      // a draft left open here would not be listed again for 45 days: retry
      // the close once in this run. Each attempt rereads the pull request
      // first, so one marked ready or closed meanwhile is left alone.
      const close = async () => {
        const {data: current} = await github.rest.pulls.get({...repo, pull_number: number});
        if (current.state !== 'open' || current.draft !== true) {
          core.info(`Kept #${number}: ${current.state !== 'open' ? 'no longer open' : 'marked ready'}`);
          return false;
        }
        await github.rest.pulls.update({...repo, pull_number: number, state: 'closed'});
        return true;
      };
      let done;
      try { done = await close(); } catch (error) { await sleep(PAUSE_MS * 2); done = await close(); }
      if (done) {
        core.info(`Closed draft #${number} (last activity ${pr.updated_at}).`);
        closed.push(number);
      }
    } catch (error) {
      // Report only the status: a request error can echo the pull request's text.
      core.warning(`Could not close draft #${number}: ${error.status ? `GitHub API returned ${Number(error.status)}`
        : error.name}.`);
      failed.push(number);
    }
    if (!dryRun && index < candidates.length - 1) await sleep(PAUSE_MS);
  }

  if (core.summary) {
    const verb = dryRun ? 'Would close' : 'Closed';
    await core.summary.addHeading(`Inactive draft pull requests: ${verb.toLowerCase()} ${closed.length}`, 3)
      .addRaw(`${verb}: ${closed.length ? closed.map((n) => `#${n}`).join(', ') : 'none'}`, true)
      .addRaw(failed.length ? `Failed: ${failed.map((n) => `#${n}`).join(', ')}` : '', true)
      .addRaw(skipped.length ? `Skipped (${EXEMPT_LABEL} unconfirmed): ${skipped.map((n) => `#${n}`).join(', ')}` : '',
        true)
      .write();
  }
  core.setOutput('closed', closed.join(','));
  if (failed.length) {
    core.setFailed(`Could not close ${failed.length} draft pull request(s): ${failed.map((n) => `#${n}`).join(', ')}.`);
  }
  return {cutoff, closed, failed, skipped};
}

module.exports = {INACTIVE_DAYS, MARKER, closeNotice, isInactiveDraft, findCandidates, run};
