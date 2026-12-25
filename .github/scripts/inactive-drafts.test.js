'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const drafts = require('./inactive-drafts.js');
const issues = require('./inactive-issues.js');
const keepOpen = require('./inactive-keep-open-cases.js');

const {INACTIVE_DAYS, MARKER, closeNotice, isInactiveDraft, run} = drafts;
const {APP_SLUG, PAUSE_MS} = issues;
const NOW = new Date('2026-12-23T18:00:00Z');
// 45 days before NOW.
const CUTOFF = new Date('2026-11-08T18:00:00Z');
const BOT = `${APP_SLUG}[bot]`;
const context = {repo: {owner: 'gesher-runtime', repo: 'gesher'}};

const pr = (number, updated, extra = {}) =>
  ({number, state: 'open', draft: true, updated_at: updated, comments: 0, labels: [], title: `t${number}`, ...extra});
const notice = (created, login = BOT) => ({user: {login}, body: closeNotice(), created_at: created});

function fakeCore() {
  const core = {logs: [], warnings: [], outputs: {}, failed: null};
  core.info = (m) => core.logs.push(m);
  core.warning = (m) => core.warnings.push(m);
  core.setOutput = (k, v) => { core.outputs[k] = v; };
  core.setFailed = (m) => { core.failed = m; };
  return core;
}

// A fake Octokit over a list of pull requests and their comments that records writes.
// changed overrides every read of a pull request; rereads[n][i] overrides only
// the i-th read of pull request n (0 is the reread after the listing).
function fakeGithub(pulls, {comments = {}, failClose = new Map(), changed = {}, rereads = {}} = {}) {
  const calls = [];
  const reads = new Map();
  const byNumber = new Map(pulls.map((p) => [p.number, p]));
  const listed = [];
  const rest = {
    pulls: {
      list: Symbol('pulls.list'),
      async get({pull_number}) {
        calls.push(['get', pull_number]);
        const index = reads.get(pull_number) || 0;
        reads.set(pull_number, index + 1);
        return {data: {...byNumber.get(pull_number), ...(changed[pull_number] || {}),
          ...((rereads[pull_number] || [])[index] || {})}};
      },
      async update(args) {
        const left = failClose.get(args.pull_number) || 0;
        if (left > 0) {
          failClose.set(args.pull_number, left - 1);
          throw Object.assign(new Error('boom'), {status: 502});
        }
        calls.push(['close', args]);
        return {data: {}};
      },
    },
    issues: {
      listComments: Symbol('issues.listComments'),
      async createComment({issue_number, body}) { calls.push(['comment', issue_number, body]); return {data: {}}; },
      // Draft closing must never use these.
      async update() { throw new Error('issues.update must not be used for pull requests'); },
    },
    git: {async deleteRef() { throw new Error('branches must never be deleted'); }},
  };
  const github = {rest, calls, listed, paginate: async (method, params) => {
    assert.equal(method, rest.issues.listComments);
    return comments[params.issue_number] || [];
  }};
  github.paginate.iterator = (method, params) => {
    assert.equal(method, rest.pulls.list);
    assert.deepEqual(params, {...context.repo, state: 'open', sort: 'updated', direction: 'asc', per_page: 100});
    const sorted = [...pulls].sort((a, b) => Date.parse(a.updated_at) - Date.parse(b.updated_at));
    return (async function* pages() {
      for (let i = 0; i < sorted.length; i += 2) {
        listed.push(i / 2);
        yield {data: sorted.slice(i, i + 2)};
      }
    })();
  };
  return github;
}

const noSleep = async () => {};
const closeArgs = (number) => ['close', {...context.repo, pull_number: number, state: 'closed'}];

test('the cutoff is exactly 45 days before now and is exclusive', () => {
  assert.equal(INACTIVE_DAYS, 45);
  assert.equal(issues.cutoffFor(NOW, INACTIVE_DAYS).toISOString(), CUTOFF.toISOString());
  assert.equal(isInactiveDraft(pr(1, '2026-11-08T17:59:59Z'), CUTOFF), true);
  assert.equal(isInactiveDraft(pr(1, '2026-11-08T18:00:00Z'), CUTOFF), false);
  assert.equal(isInactiveDraft(pr(1, '2026-11-20T00:00:00Z'), CUTOFF), false);
});

test('only open drafts are inactive: ready, closed and unreadable pull requests never are', () => {
  const old = '2026-01-01T00:00:00Z';
  assert.equal(isInactiveDraft(pr(1, old), CUTOFF), true);
  assert.equal(isInactiveDraft(pr(1, old, {draft: false}), CUTOFF), false);
  assert.equal(isInactiveDraft(pr(1, old, {draft: undefined}), CUTOFF), false);
  assert.equal(isInactiveDraft(pr(1, old, {state: 'closed'}), CUTOFF), false);
  assert.equal(isInactiveDraft(pr(1, undefined), CUTOFF), false);
});

test('the age rule ignores labels: keep-open is judged by who applied it', () => {
  const old = '2026-01-01T00:00:00Z';
  assert.equal(isInactiveDraft(pr(1, old, {labels: [{name: 'keep-open'}]}), CUTOFF), true);
  assert.equal(issues.isExempt(pr(1, old, {labels: [{name: 'Keep-Open'}]})), true);
  assert.equal(issues.isExempt(pr(1, old, {labels: [{name: 'keep-open-later'}]})), false);
});

test('the notice is in English, marked, says the branch is kept, and differs from the issue notice', () => {
  const text = closeNotice();
  assert.ok(text.startsWith(`${MARKER}\n`));
  assert.notEqual(MARKER, issues.MARKER);
  assert.match(text, /draft pull request has had no activity for 45 days, so it is being closed/);
  assert.match(text, /Its branch is kept\./);
  assert.match(text, /comment here and we will reopen it, or open a new pull request from the same branch/);
  assert.doesNotMatch(text, /[\u0590-\u05ff]/);
});

test('the issue notice is never mistaken for a draft notice', () => {
  const issueNotice = {user: {login: BOT}, body: issues.closeNotice(context.repo), created_at: '2026-10-01T00:00:00Z'};
  const old = pr(1, '2026-10-01T00:00:00Z');
  assert.equal(issues.needsNotice(old, [issueNotice], BOT, MARKER), true);
  assert.equal(issues.needsNotice(old, [notice('2026-10-01T00:00:00Z')], BOT, MARKER), false);
  // The issue rule keeps its own marker by default.
  assert.equal(issues.needsNotice(old, [notice('2026-10-01T00:00:00Z')], BOT), true);
});

test('a real run comments, then closes only inactive drafts, keeps branches, and stops at active ones', async () => {
  const pulls = [
    pr(10, '2026-10-01T00:00:00Z'),
    pr(11, '2026-11-08T17:59:59Z'),
    pr(12, '2026-09-01T00:00:00Z', {draft: false}),
    pr(13, '2026-11-08T18:00:00Z'),
    pr(14, '2026-12-20T00:00:00Z'),
    pr(15, '2026-12-21T00:00:00Z'),
    pr(16, '2026-12-22T00:00:00Z'),
  ];
  const github = fakeGithub(pulls);
  const core = fakeCore();
  const sleeps = [];
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW,
    sleep: async (ms) => sleeps.push(ms)});
  assert.deepEqual(result.closed, [10, 11]);
  assert.deepEqual(result.failed, []);
  // Warning comment first, then a reread and the close; the ready #12 is never read or written.
  assert.deepEqual(github.calls, [
    ['get', 10], ['comment', 10, closeNotice()], ['get', 10], closeArgs(10),
    ['get', 11], ['comment', 11, closeNotice()], ['get', 11], closeArgs(11),
  ]);
  // Pages are [12, 10], [11, 13], [14, 15], [16]: the active #13 ends the listing.
  assert.deepEqual(github.listed, [0, 1]);
  assert.deepEqual(sleeps, [PAUSE_MS]);
  assert.equal(core.outputs.closed, '10,11');
  assert.equal(core.failed, null);
  assert.ok(core.logs.every((line) => !/\bt1\d\b/.test(line)), 'titles are never logged');
});

test('a dry run only reads and reports what it would close', async () => {
  const github = fakeGithub([pr(20, '2026-10-01T00:00:00Z'), pr(21, '2026-12-01T00:00:00Z'),
    pr(22, '2026-10-02T00:00:00Z', {draft: false})]);
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: true, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [20]);
  assert.deepEqual(github.calls, [['get', 20]]);
  assert.ok(core.logs.includes('Would close draft #20 (last activity 2026-10-01T00:00:00Z).'));
  assert.equal(core.outputs.closed, '20');
});

test('a real run refuses any identity other than the repository App', async () => {
  for (const appSlug of ['', 'github-actions', 'other-app']) {
    const github = fakeGithub([pr(30, '2026-10-01T00:00:00Z')]);
    await assert.rejects(run({github, context, core: fakeCore(), dryRun: false, appSlug, now: NOW, sleep: noSleep}),
      /Unexpected GitHub App/);
    assert.deepEqual(github.calls, []);
  }
});

test('a draft marked ready, labeled keep-open by a writer, or with activity after the listing is kept', async () => {
  const github = keepOpen.addKeepOpenApi(fakeGithub([pr(40, '2026-10-01T00:00:00Z'), pr(41, '2026-10-02T00:00:00Z'),
    pr(42, '2026-10-03T00:00:00Z'), pr(43, '2026-10-04T00:00:00Z')], {changed: {
    40: {draft: false, updated_at: '2026-12-23T17:00:00Z'},
    41: {labels: [{name: 'keep-open'}]},
    // A pushed commit or a review moved updated_at.
    42: {updated_at: '2026-12-23T17:30:00Z'},
  }}), {events: {41: [keepOpen.labeled('maintainer', '2026-12-23T17:00:00Z')]}});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [43]);
  assert.ok(core.logs.includes('Kept #40: it changed after the listing (no longer a draft).'));
  assert.ok(core.logs.includes('Kept draft #41: labeled keep-open by maintainer (maintain).'));
  assert.ok(core.logs.includes('Kept #42: it changed after the listing.'));
});

for (const c of keepOpen.CASES) {
  test(`keep-open on a draft ${c.name}: ${c.expect}`, async () => {
    for (const dryRun of [false, true]) {
      const github = keepOpen.addKeepOpenApi(fakeGithub([pr(80, '2026-09-20T00:00:00Z', {
        labels: [{name: 'keep-open'}], created_at: keepOpen.OPENED})]),
      {events: {80: c.events}, failRole: c.failRole, roleData: c.roleData});
      const core = fakeCore();
      const result = await run({github, context, core, dryRun, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
      const writes = github.calls.filter(([kind]) => kind === 'comment' || kind === 'close');
      if (c.expect === 'closed') {
        assert.deepEqual(result.closed, [80]);
        assert.deepEqual(writes, dryRun ? [] : [['comment', 80, closeNotice()], closeArgs(80)]);
        assert.ok(core.logs.some((line) => line.startsWith('Ignored keep-open on draft #80: applied by ')));
      } else {
        assert.deepEqual(result.closed, []);
        assert.deepEqual(writes, []);
      }
      assert.deepEqual(result.skipped, c.expect === 'skipped' ? [80] : []);
      if (c.expect === 'skipped') {
        assert.equal(core.warnings.length, 1);
        assert.match(core.warnings[0],
          /^Skipped draft #80: could not confirm who labeled it keep-open \(.+\); it is left open/);
        if (c.reason) assert.ok(core.warnings[0].includes(`(${c.reason})`));
      }
      assert.equal(core.failed, null);
      if (c.noLookup) assert.ok(!github.calls.some(([kind]) => kind === 'permission'));
    }
  });
}

test('bot-only activity counts, as for issues: a bot comment moves updated_at and keeps the draft', async () => {
  // Nothing from a person since September, but a bot commented in December.
  const github = fakeGithub([pr(50, '2026-12-10T00:00:00Z', {comments: 1})], {comments: {50: [
    {user: {login: 'some-ci[bot]'}, body: 'build ok', created_at: '2026-12-10T00:00:00Z'}]}});
  const result = await run({github, context, core: fakeCore(), dryRun: false, appSlug: APP_SLUG, now: NOW,
    sleep: noSleep});
  assert.deepEqual(result.closed, []);
  assert.deepEqual(github.calls, []);
});

test('an earlier notice whose close failed is not repeated, and a newer comment brings a new one', async () => {
  const github = fakeGithub([pr(60, '2026-10-01T00:00:00Z', {comments: 1}),
    pr(61, '2026-10-02T00:00:00Z', {comments: 2})], {comments: {
    60: [notice('2026-10-01T00:00:00Z')],
    61: [notice('2026-09-01T00:00:00Z'), {user: {login: 'author'}, body: 'still on it', created_at: '2026-10-02T00:00:00Z'}],
  }});
  const result = await run({github, context, core: fakeCore(), dryRun: false, appSlug: APP_SLUG, now: NOW,
    sleep: noSleep});
  assert.deepEqual(result.closed, [60, 61]);
  assert.deepEqual(github.calls.filter(([kind]) => kind !== 'get'),
    [closeArgs(60), ['comment', 61, closeNotice()], closeArgs(61)]);
});

test('a close is retried once; a second failure is reported without text and the sweep goes on', async () => {
  const github = fakeGithub([pr(70, '2026-10-01T00:00:00Z'), pr(71, '2026-10-02T00:00:00Z'),
    pr(72, '2026-10-03T00:00:00Z')], {failClose: new Map([[70, 2], [71, 1]])});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [71, 72]);
  assert.deepEqual(result.failed, [70]);
  assert.deepEqual(core.warnings, ['Could not close draft #70: GitHub API returned 502.']);
  assert.equal(core.failed, 'Could not close 1 draft pull request(s): #70.');
});

test('a draft marked ready or closed between the notice and the close is not closed', async () => {
  const github = fakeGithub([pr(100, '2026-10-01T00:00:00Z'), pr(101, '2026-10-02T00:00:00Z'),
    pr(102, '2026-10-03T00:00:00Z')], {rereads: {
    100: [{}, {draft: false}],
    101: [{}, {state: 'closed'}],
  }});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [102]);
  assert.deepEqual(result.failed, []);
  assert.ok(!github.calls.some(([kind, args]) => kind === 'close' && args.pull_number !== 102),
    'pulls.update is never called for #100 or #101');
  assert.deepEqual(github.calls.filter(([, n]) => n === 100),
    [['get', 100], ['comment', 100, closeNotice()], ['get', 100]]);
  assert.ok(core.logs.includes('Kept #100: marked ready'));
  assert.ok(core.logs.includes('Kept #101: no longer open'));
  assert.ok(!core.logs.some((line) => /Closed draft #10[01]\b/.test(line)));
  assert.equal(core.outputs.closed, '102');
  assert.equal(core.failed, null);
});

test('the retry rereads too: a draft marked ready after a failed close is not closed', async () => {
  const github = fakeGithub([pr(110, '2026-10-01T00:00:00Z')], {failClose: new Map([[110, 1]]),
    rereads: {110: [{}, {}, {draft: false}]}});
  const core = fakeCore();
  let updates = 0;
  const update = github.rest.pulls.update;
  github.rest.pulls.update = (args) => { updates += 1; return update(args); };
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, []);
  assert.deepEqual(result.failed, []);
  // Only the first, failed attempt reached pulls.update.
  assert.equal(updates, 1);
  assert.deepEqual(github.calls, [['get', 110], ['comment', 110, closeNotice()], ['get', 110], ['get', 110]]);
  assert.ok(core.logs.includes('Kept #110: marked ready'));
  assert.equal(core.failed, null);
});
