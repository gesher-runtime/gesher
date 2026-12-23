'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const inactive = require('./inactive-issues.js');

const {APP_SLUG, MARKER, EXEMPT_LABEL, cutoffFor, isExempt, isInactive, needsNotice, closeNotice, run} = inactive;
const NOW = new Date('2026-12-23T18:00:00Z');
const CUTOFF = new Date('2026-11-23T18:00:00Z');
const BOT = `${APP_SLUG}[bot]`;
const context = {repo: {owner: 'gesher-runtime', repo: 'gesher'}};

const issue = (number, updated, extra = {}) =>
  ({number, state: 'open', updated_at: updated, comments: 0, closed_at: null, title: `t${number}`, ...extra});
const notice = (created, login = BOT) => ({user: {login}, body: closeNotice(context.repo), created_at: created});

function fakeCore() {
  const core = {logs: [], warnings: [], outputs: {}, failed: null};
  core.info = (m) => core.logs.push(m);
  core.warning = (m) => core.warnings.push(m);
  core.setOutput = (k, v) => { core.outputs[k] = v; };
  core.setFailed = (m) => { core.failed = m; };
  return core;
}

// A fake Octokit over a list of issues and their comments that records writes.
function fakeGithub(issues, {comments = {}, failClose = new Set(), changed = {}} = {}) {
  const calls = [];
  const byNumber = new Map(issues.map((i) => [i.number, i]));
  const listed = [];
  const rest = {issues: {
    listForRepo: Symbol('listForRepo'),
    listComments: Symbol('listComments'),
    async get({issue_number}) {
      calls.push(['get', issue_number]);
      return {data: {...byNumber.get(issue_number), ...(changed[issue_number] || {})}};
    },
    async createComment({issue_number, body}) { calls.push(['comment', issue_number, body]); return {data: {}}; },
    async update({issue_number, state, state_reason}) {
      if (failClose.has(issue_number)) throw Object.assign(new Error('boom'), {status: 502});
      calls.push(['close', issue_number, state, state_reason]);
      return {data: {}};
    },
  }};
  const github = {rest, calls, listed, paginate: async (method, params) => {
    assert.equal(method, rest.issues.listComments);
    return comments[params.issue_number] || [];
  }};
  github.paginate.iterator = (method, params) => {
    assert.equal(method, rest.issues.listForRepo);
    assert.deepEqual(params, {...context.repo, state: 'open', sort: 'updated', direction: 'asc', per_page: 100});
    // GitHub's order for sort=updated&direction=asc, two issues per page.
    const sorted = [...issues].sort((a, b) => Date.parse(a.updated_at) - Date.parse(b.updated_at));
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

test('the cutoff is exactly 30 days before now and is exclusive', () => {
  assert.equal(cutoffFor(NOW).toISOString(), CUTOFF.toISOString());
  assert.equal(isInactive(issue(1, '2026-11-23T17:59:59Z'), CUTOFF), true);
  assert.equal(isInactive(issue(1, '2026-11-23T18:00:00Z'), CUTOFF), false);
  assert.equal(isInactive(issue(1, '2026-12-01T00:00:00Z'), CUTOFF), false);
});

test('pull requests, closed issues and unreadable dates are never inactive issues', () => {
  assert.equal(isInactive(issue(1, '2026-01-01T00:00:00Z', {pull_request: {url: 'x'}}), CUTOFF), false);
  assert.equal(isInactive(issue(1, '2026-01-01T00:00:00Z', {state: 'closed'}), CUTOFF), false);
  assert.equal(isInactive(issue(1, undefined), CUTOFF), false);
});

test('an issue labeled keep-open is never inactive, whatever its age', () => {
  assert.equal(EXEMPT_LABEL, 'keep-open');
  const old = '2026-01-01T00:00:00Z';
  assert.equal(isInactive(issue(1, old, {labels: [{name: 'keep-open'}]}), CUTOFF), false);
  assert.equal(isInactive(issue(1, old, {labels: [{name: 'bug'}, {name: 'Keep-Open'}]}), CUTOFF), false);
  assert.equal(isInactive(issue(1, old, {labels: ['keep-open']}), CUTOFF), false);
  assert.equal(isInactive(issue(1, old, {labels: [{name: 'bug'}, {name: 'keep-open-later'}]}), CUTOFF), true);
  assert.equal(isInactive(issue(1, old, {labels: []}), CUTOFF), true);
  assert.equal(isExempt(issue(1, old)), false);
});

test('the notice is in English, marked, and points to a new issue on the latest release', () => {
  const text = closeNotice(context.repo);
  assert.ok(text.startsWith(`${MARKER}\n`));
  assert.match(text, /no activity for 30 days/);
  assert.match(text, /closed as no longer relevant/);
  assert.match(text, /\(https:\/\/github\.com\/gesher-runtime\/gesher\/releases\/latest\)/);
  assert.match(text, /please open a new issue \(or comment here and we will reopen this one\)/);
  assert.doesNotMatch(text, /[\u0590-\u05ff]/);
});

test('an earlier notice is reused only when it is the last comment and nothing happened after it', () => {
  const open = issue(1, '2026-10-01T00:00:00Z');
  assert.equal(needsNotice(open, [], BOT), true);
  assert.equal(needsNotice(open, [notice('2026-10-01T00:00:00Z')], BOT), false);
  assert.equal(needsNotice(open, [notice('2026-10-01T00:00:00Z'), {user: {login: 'someone'}, body: 'still broken',
    created_at: '2026-10-02T00:00:00Z'}], BOT), true);
  assert.equal(needsNotice(open, [notice('2026-10-01T00:00:00Z', 'impostor')], BOT), true);
  // Reopened later without a comment: GitHub clears closed_at and moves updated_at.
  assert.equal(needsNotice(issue(1, '2026-10-05T00:00:00Z'), [notice('2026-10-01T00:00:00Z')], BOT), true);
  // The notice itself moved updated_at a few seconds after it was posted (a close that failed).
  assert.equal(needsNotice(issue(1, '2026-10-01T00:00:05Z'), [notice('2026-10-01T00:00:00Z')], BOT), false);
});

test('a real run comments on and closes as not planned only inactive issues, and stops listing at active ones', async () => {
  const issues = [
    issue(10, '2026-10-01T00:00:00Z'),
    issue(11, '2026-11-23T17:59:59Z'),
    issue(12, '2026-09-01T00:00:00Z', {pull_request: {url: 'x'}}),
    issue(13, '2026-11-23T18:00:00Z'),
    issue(14, '2026-12-20T00:00:00Z'),
    issue(15, '2026-12-21T00:00:00Z'),
    issue(16, '2026-12-22T00:00:00Z'),
  ];
  const github = fakeGithub(issues);
  const core = fakeCore();
  const sleeps = [];
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW,
    sleep: async (ms) => sleeps.push(ms)});
  assert.deepEqual(result.closed, [10, 11]);
  assert.deepEqual(result.failed, []);
  const writes = github.calls.filter(([kind]) => kind !== 'get');
  assert.deepEqual(writes, [
    ['comment', 10, closeNotice(context.repo)], ['close', 10, 'closed', 'not_planned'],
    ['comment', 11, closeNotice(context.repo)], ['close', 11, 'closed', 'not_planned'],
  ]);
  // Pages are [12, 10], [11, 13], [14, 15], [16]: the active #13 ends the listing.
  assert.deepEqual(github.listed, [0, 1]);
  assert.deepEqual(sleeps, [inactive.PAUSE_MS]);
  assert.equal(core.outputs.closed, '10,11');
  assert.equal(core.failed, null);
  assert.ok(core.logs.every((line) => !/\bt1\d\b/.test(line)), 'titles are never logged');
});

test('a dry run only reads and reports what it would close', async () => {
  const github = fakeGithub([issue(20, '2026-10-01T00:00:00Z'), issue(21, '2026-12-01T00:00:00Z')]);
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: true, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [20]);
  assert.deepEqual(github.calls, [['get', 20]]);
  assert.ok(core.logs.some((line) => line === 'Would close #20 (last activity 2026-10-01T00:00:00Z).'));
  assert.equal(core.outputs.closed, '20');
});

test('a real run refuses any identity other than the repository App', async () => {
  for (const appSlug of ['', 'github-actions', 'other-app']) {
    const github = fakeGithub([issue(30, '2026-10-01T00:00:00Z')]);
    await assert.rejects(run({github, context, core: fakeCore(), dryRun: false, appSlug, now: NOW, sleep: noSleep}),
      /Unexpected GitHub App/);
    assert.deepEqual(github.calls, []);
  }
});

test('an issue that changed since the listing is kept', async () => {
  const github = fakeGithub([issue(40, '2026-10-01T00:00:00Z')],
    {changed: {40: {updated_at: '2026-12-23T17:00:00Z', comments: 1}}});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, []);
  assert.deepEqual(github.calls, [['get', 40]]);
});

test('an earlier notice whose close failed is not repeated', async () => {
  const github = fakeGithub([issue(50, '2026-10-01T00:00:00Z', {comments: 1})],
    {comments: {50: [notice('2026-10-01T00:00:00Z')]}});
  const result = await run({github, context, core: fakeCore(), dryRun: false, appSlug: APP_SLUG, now: NOW,
    sleep: noSleep});
  assert.deepEqual(result.closed, [50]);
  assert.deepEqual(github.calls.filter(([kind]) => kind !== 'get'), [['close', 50, 'closed', 'not_planned']]);
});

test('a failed close is reported without its text, and the sweep goes on', async () => {
  const github = fakeGithub([issue(60, '2026-10-01T00:00:00Z'), issue(61, '2026-10-02T00:00:00Z')],
    {failClose: new Set([60])});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [61]);
  assert.deepEqual(result.failed, [60]);
  assert.deepEqual(core.warnings, ['Could not close #60: GitHub API returned 502.']);
  assert.equal(core.failed, 'Could not close 1 issue(s): #60.');
});

test('a keep-open issue is skipped without stopping the listing, also when labeled after the listing', async () => {
  const github = fakeGithub([
    issue(70, '2026-09-01T00:00:00Z', {labels: [{name: 'keep-open'}]}),
    issue(71, '2026-10-01T00:00:00Z'),
    issue(72, '2026-10-02T00:00:00Z'),
  ], {changed: {72: {labels: [{name: 'keep-open'}]}}});
  const core = fakeCore();
  const result = await run({github, context, core, dryRun: false, appSlug: APP_SLUG, now: NOW, sleep: noSleep});
  assert.deepEqual(result.closed, [71]);
  assert.deepEqual(github.calls.filter(([kind]) => kind !== 'get'),
    [['comment', 71, closeNotice(context.repo)], ['close', 71, 'closed', 'not_planned']]);
  assert.ok(core.logs.includes('Kept #72: it changed after the listing (labeled keep-open).'));
});
