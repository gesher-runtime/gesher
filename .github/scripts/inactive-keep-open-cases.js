'use strict';

// Shared fixtures for who applied keep-open, used by inactive-issues.test.js
// and inactive-drafts.test.js. Each case lists the item's issue events, the
// current repository role of each human actor, and the expected outcome:
// 'kept' (the label protects), 'closed' (it does not) or 'skipped' (it could
// not be confirmed, so nothing is written).

const BOT_LOGIN = 'gesher-runtime-automation[bot]';
const OPENED = '2026-09-01T00:00:00Z';

const user = (login) => ({login, type: 'User'});
const labeled = (actor, at, name = 'keep-open') =>
  ({event: 'labeled', label: {name}, actor: typeof actor === 'string' ? user(actor) : actor, created_at: at});
const unlabeled = (actor, at) => ({event: 'unlabeled', label: {name: 'keep-open'}, actor: user(actor), created_at: at});

const ROLES = {
  owner: {role_name: 'admin', permission: 'admin'},
  maintainer: {role_name: 'maintain', permission: 'write'},
  writer: {role_name: 'write', permission: 'write'},
  triager: {role_name: 'triage', permission: 'read'},
  reporter: {role_name: 'read', permission: 'read'},
  // A custom organization role is judged by its legacy base permission.
  'custom-writer': {role_name: 'release-manager', permission: 'write'},
  'custom-reader': {role_name: 'helper', permission: 'read'},
};

const CASES = [
  {name: 'labeled by a writer', events: [labeled('writer', '2026-09-10T00:00:00Z')], expect: 'kept'},
  {name: 'labeled by an admin', events: [labeled('owner', '2026-09-10T00:00:00Z')], expect: 'kept'},
  {name: 'labeled by a maintainer', events: [labeled('maintainer', '2026-09-10T00:00:00Z')], expect: 'kept'},
  {name: 'labeled by a custom role based on write', events: [labeled('custom-writer', '2026-09-10T00:00:00Z')],
    expect: 'kept'},
  {name: 'labeled by a triage-role user', events: [labeled('triager', '2026-09-10T00:00:00Z')], expect: 'closed'},
  {name: 'labeled by a custom role based on read', events: [labeled('custom-reader', '2026-09-10T00:00:00Z')],
    expect: 'closed'},
  // A template or a link with preset labels: a labeled event by the opener at opening.
  {name: 'labeled at opening by a read-only opener',
    events: [labeled('reporter', OPENED, 'bug'), labeled('reporter', OPENED)], expect: 'closed'},
  {name: 'labeled by the repository bot',
    events: [labeled({login: BOT_LOGIN, type: 'Bot'}, '2026-09-10T00:00:00Z')], expect: 'closed', noLookup: true},
  {name: 'labeled by another bot',
    events: [labeled({login: 'github-actions[bot]', type: 'Bot'}, '2026-09-10T00:00:00Z')], expect: 'closed',
    noLookup: true},
  {name: 'relabeled by a writer after a non-writer',
    events: [labeled('reporter', OPENED), unlabeled('writer', '2026-09-05T00:00:00Z'),
      labeled('writer', '2026-09-06T00:00:00Z')], expect: 'kept'},
  {name: 'relabeled by a non-writer after a writer',
    events: [labeled('writer', OPENED), unlabeled('triager', '2026-09-05T00:00:00Z'),
      labeled('triager', '2026-09-06T00:00:00Z')], expect: 'closed'},
  {name: 'permission lookup fails', events: [labeled('writer', '2026-09-10T00:00:00Z')], failRole: 502,
    expect: 'skipped'},
  {name: 'permission lookup finds no such user', events: [labeled('writer', '2026-09-10T00:00:00Z')], failRole: 404,
    expect: 'skipped'},
  // The label name is matched without regard to case, as isExemptLabel does.
  {name: 'labeled Keep-Open (other case) by a writer',
    events: [labeled('writer', '2026-09-10T00:00:00Z', 'Keep-Open')], expect: 'kept'},
  {name: 'permission lookup returns empty data', events: [labeled('writer', '2026-09-10T00:00:00Z')],
    roleData: {}, expect: 'skipped', reason: 'permission of writer missing'},
  {name: 'permission lookup returns no permission field', events: [labeled('writer', '2026-09-10T00:00:00Z')],
    roleData: {user: {login: 'writer'}}, expect: 'skipped',
    reason: 'permission of writer missing'},
  {name: 'no labeled event', events: [labeled('writer', '2026-09-10T00:00:00Z', 'bug')], expect: 'skipped'},
  {name: 'labeled event without an actor', events: [{event: 'labeled', label: {name: 'keep-open'}, actor: null,
    created_at: '2026-09-10T00:00:00Z'}], expect: 'skipped'},
  {name: 'events unreadable', events: null, expect: 'skipped'},
];

// Adds issues.listEvents and repos.getCollaboratorPermissionLevel to a fake
// Octokit. events maps an item number to its events (null: the read fails);
// failRole is the status every permission lookup fails with, if any;
// roleData, if given, is what every permission lookup returns as its data.
function addKeepOpenApi(github, {events = {}, failRole = 0, roleData} = {}) {
  github.rest.issues.listEvents = Symbol('issues.listEvents');
  github.rest.repos = {async getCollaboratorPermissionLevel({username}) {
    github.calls.push(['permission', username]);
    if (failRole) throw Object.assign(new Error('boom'), {status: failRole});
    if (roleData !== undefined) return {data: roleData};
    if (/\[bot\]$/.test(username)) throw Object.assign(new Error('bots are not users'), {status: 404});
    return {data: {user: {login: username}, ...ROLES[username]}};
  }};
  const paginate = github.paginate;
  github.paginate = async (method, params) => {
    if (method !== github.rest.issues.listEvents) return paginate(method, params);
    github.calls.push(['events', params.issue_number]);
    const list = events[params.issue_number];
    if (list === null) throw Object.assign(new Error('boom'), {status: 500});
    return list || [];
  };
  github.paginate.iterator = paginate.iterator;
  return github;
}

module.exports = {BOT_LOGIN, OPENED, ROLES, CASES, labeled, unlabeled, addKeepOpenApi};
