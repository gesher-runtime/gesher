"""Offline versioning and release publisher state-machine regressions."""
from copy import deepcopy
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from github_read import GitHubReadError
import publish_release as pub
from release_version import API, REPOSITORY, REPOSITORY_ID, build_version, installer_name, portable_name, stable_version


HEAD = 'a' * 40
MAIN = 'b' * 40
BLOB = 'c' * 40
ANNOTATED = 'd' * 40
# Protected main's ci.yml blobs: OLD before the run, NEWER merged after it.
OLD_BLOB = '4' * 40
NEWER_BLOB = '5' * 40
# Protected main's tips, newest last: OLDER, then TIP when the tag's CI run was
# created (ci.yml BLOB), then MERGED and MAIN, which changed ci.yml to NEWER_BLOB.
OLDER = '3' * 40
TIP = '6' * 40
MERGED = '7' * 40
TAG = 'v0.2.1'
RUN = 101
ATTEMPT = 2
SUITE = 111
PUBLISH_RUN = 201
WORKFLOW = 202
PACKAGE = 301
ARCHIVE = 401
DRAFT = 501
CLAIM = 'f' * 64
DIGEST = 'sha256:' + 'e' * 64
RUN_CREATED = '2026-01-18T12:50:00Z'
START = '2026-01-18T13:00:00Z'
CREATED = '2026-01-18T13:01:00Z'
END = '2026-01-18T13:02:00Z'
REPO = {'id': REPOSITORY_ID, 'full_name': REPOSITORY}
SOURCE = pub.Source(TAG, HEAD, RUN, ATTEMPT, SUITE, RUN_CREATED)
ACTIVITY = f'{API}/activity?ref=refs/heads/main&per_page=100'
TIP_IN_MAIN = f'{API}/compare/{TIP}...{MAIN}'
CI_AT_TIP = f'{API}/contents/{pub.CI_PATH}?ref={TIP}'
ISSUER = pub.Issuer(WORKFLOW, PUBLISH_RUN, 2, MAIN)
PREVIOUS = pub.Issuer(WORKFLOW, PUBLISH_RUN, 1, MAIN)
PAYLOAD = b'tested installer bytes; never executed by the publisher'
PORTABLE_PAYLOAD = b'tested portable ZIP bytes; never executed by the publisher'


def release_row(identity, tag, *, draft=False, prerelease=False):
    name = installer_name(stable_version(tag)) if stable_version(tag) else 'invalid'
    return {
        'id': identity, 'tag_name': tag, 'draft': draft, 'prerelease': prerelease,
        'published_at': None if draft else END,
        'html_url': f'https://github.com/{REPOSITORY}/releases/tag/{tag}',
        'assets': [{
            'id': identity * 10, 'name': name, 'state': 'uploaded', 'size': 33, 'digest': DIGEST,
            'browser_download_url': f'https://github.com/{REPOSITORY}/releases/download/{tag}/{name}',
        }],
    }


class BuildVersionTests(unittest.TestCase):
    def setUp(self):
        self.env = {'GITHUB_REPOSITORY': REPOSITORY, 'GITHUB_REPOSITORY_ID': str(REPOSITORY_ID),
                    'GITHUB_REF': 'refs/heads/main', 'GITHUB_EVENT_NAME': 'push', 'GITHUB_RUN_NUMBER': '526'}
        invalid = release_row(7, 'v9.0.0')
        invalid['assets'][0]['digest'] = None
        missing_installer = release_row(8, 'v8.0.0')
        missing_installer['assets'] = []
        self.catalog = [
            release_row(1, 'v0.2.8'), release_row(2, '0.2.10'), release_row(3, 'v9.0.0', prerelease=True),
            release_row(4, 'v10.0.0', draft=True), release_row(5, 'v1.2.3-rc1'),
            release_row(6, 'v01.0.0'), invalid, missing_installer,
        ]

    def read(self, endpoint):
        self.assertEqual(endpoint, f'{API}/releases?per_page=100&page=1')
        return self.catalog

    def test_only_actual_upstream_tag_push_gets_three_components(self):
        self.env['GITHUB_REF'] = f'refs/tags/{TAG}'
        self.assertEqual(build_version(self.env, lambda _: self.fail('Tag build must not use the release feed')), '0.2.1')
        for tag in ('v0.1.65535', 'v00.2.1', 'v65536.1.1', 'v0.2.1-rc1'):
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                build_version(dict(self.env, GITHUB_REF=f'refs/tags/{tag}'), self.read)

    def test_main_pr_and_manual_tag_dispatch_use_highest_eligible_release(self):
        self.assertEqual(build_version(self.env, self.read), '0.2.10.526')
        self.assertEqual(build_version(dict(self.env, GITHUB_REF='refs/pull/11/merge',
                                            GITHUB_EVENT_NAME='pull_request'), self.read), '0.2.10.526')
        self.assertEqual(build_version(dict(self.env, GITHUB_REF='refs/tags/v9.0.0',
                                            GITHUB_EVENT_NAME='workflow_dispatch'), self.read), '0.2.10.526')

    def test_standalone_fork_has_canonical_public_baseline_even_on_tag_push(self):
        fork = dict(self.env, GITHUB_REPOSITORY='fork/gesher', GITHUB_REPOSITORY_ID='55',
                    GITHUB_REF='refs/tags/v9.0.0')
        self.assertEqual(build_version(fork, self.read), '0.2.10.526')

    def test_no_release_seed_and_no_seed_on_api_failure(self):
        self.assertEqual(build_version(self.env, lambda _: []), '0.0.0.526')
        with self.assertRaises(GitHubReadError):
            build_version(self.env, lambda _: (_ for _ in ()).throw(GitHubReadError('unavailable')))
        with self.assertRaises(ValueError):
            build_version(dict(self.env, GITHUB_RUN_NUMBER='65536'), self.read)


class ReleaseCatalogTransportTests(unittest.TestCase):
    """Run the real script and bounded reader; adapt only gh's HTTP boundary."""

    def setUp(self):
        self.env = {'GITHUB_REPOSITORY': 'fork/gesher', 'GITHUB_REPOSITORY_ID': '55',
                    'GITHUB_REF': 'refs/heads/main', 'GITHUB_EVENT_NAME': 'workflow_dispatch',
                    'GITHUB_RUN_NUMBER': '526', 'GH_TOKEN': 'isolated-fixture-token',
                    'GH_HOST': 'must-not-receive-the-catalog.example'}
        self.stdout = io.StringIO()
        self.stderr = io.StringIO()
        self.enterContext(contextlib.redirect_stdout(self.stdout))
        self.enterContext(contextlib.redirect_stderr(self.stderr))
        self.run = self.enterContext(patch('github_read.subprocess.run'))
        self.sleep = self.enterContext(patch('github_read.time.sleep'))
        self.anonymous = self.enterContext(patch('urllib.request.urlopen',
            side_effect=AssertionError('Release catalog bypassed the authenticated bounded reader')))

    def response(self, value, *, status=200, raw=None, headers=''):
        body = json.dumps(value).encode() if raw is None else raw
        framed = (f'HTTP/2.0 {status}\r\nContent-Type: application/json\r\n{headers}\r\n').encode() + body
        error = b'' if status == 200 else f'gh: request failed (HTTP {status})'.encode()
        return subprocess.CompletedProcess([], 0 if status == 200 else 1, framed, error)

    def execute(self, **overrides):
        with patch.dict(os.environ, dict(self.env, **overrides), clear=True):
            runpy.run_path(str(Path(__file__).with_name('release_version.py')), run_name='__main__')

    def assert_requests(self, pages):
        self.assertEqual(self.run.call_count, len(pages))
        for invocation, page in zip(self.run.call_args_list, pages):
            self.assertEqual(invocation.args[0], ['gh', 'api', '--method', 'GET', '--include', '--',
                f'https://api.github.com/{API}/releases?per_page=100&page={page}'])
            self.assertTrue(invocation.kwargs['capture_output'])
            self.assertGreater(invocation.kwargs['timeout'], 0)
            self.assertLessEqual(invocation.kwargs['timeout'], 60)
            self.assertNotIn(self.env['GH_TOKEN'], repr(invocation))
        self.anonymous.assert_not_called()

    def test_fork_and_host_configuration_cannot_change_upstream_origin(self):
        self.run.return_value = self.response([release_row(1, 'v0.2.8')])
        self.execute(GITHUB_REPOSITORY='attacker.invalid/path', GITHUB_REF='refs/tags/v9.0.0')
        self.assertEqual(self.stdout.getvalue(), '0.2.8.526\n')
        self.assert_requests([1])
        self.sleep.assert_not_called()

    def test_official_non_tag_build_uses_the_same_transport(self):
        self.run.return_value = self.response([release_row(1, 'v0.2.8')])
        self.execute(GITHUB_REPOSITORY=REPOSITORY, GITHUB_REPOSITORY_ID=str(REPOSITORY_ID))
        self.assertEqual(self.stdout.getvalue(), '0.2.8.526\n')
        self.assert_requests([1])

    def test_actual_tag_push_keeps_its_zero_read_path(self):
        self.execute(GITHUB_REPOSITORY=REPOSITORY, GITHUB_REPOSITORY_ID=str(REPOSITORY_ID),
                     GITHUB_EVENT_NAME='push', GITHUB_REF='refs/tags/v0.2.1')
        self.assertEqual(self.stdout.getvalue(), '0.2.1\n')
        self.assert_requests([])

    def test_real_reader_keeps_catalog_pagination_and_version_selection(self):
        self.run.side_effect = [self.response([release_row(i, 'v0.2.1') for i in range(1, 101)]),
                                self.response([release_row(101, 'v0.3.9')])]
        self.execute()
        self.assertEqual(self.stdout.getvalue(), '0.3.9.526\n')
        self.assert_requests([1, 2])

    def test_ordinary_forbidden_response_is_fatal_without_anonymous_fallback(self):
        self.run.return_value = self.response({'message': 'Resource not accessible by integration'}, status=403)
        with self.assertRaisesRegex(GitHubReadError, r'after 1 attempt'):
            self.execute()
        self.assertEqual(self.stdout.getvalue(), '')
        self.assert_requests([1])
        self.sleep.assert_not_called()

    def test_published_reachable_quota_reset_uses_existing_bounded_reader(self):
        headers = ('Date: Wed, 01 Jan 2025 00:00:00 GMT\r\n'
                   'X-RateLimit-Remaining: 0\r\nX-RateLimit-Reset: 1735689600\r\n')
        self.run.side_effect = [self.response({'message': 'API rate limit exceeded for fixture'},
                                              status=403, headers=headers), self.response([])]
        self.execute()
        self.assertEqual(self.stdout.getvalue(), '0.0.0.526\n')
        self.assert_requests([1, 1])
        self.sleep.assert_called_once_with(1)
        self.assertIn('action=wait', self.stderr.getvalue())

    def test_unusable_quota_evidence_does_not_seed_a_version(self):
        self.run.return_value = self.response({'message': 'API rate limit exceeded for fixture'}, status=403)
        with self.assertRaisesRegex(GitHubReadError, 'quota cannot recover'):
            self.execute()
        self.assertEqual(self.stdout.getvalue(), '')
        self.assert_requests([1])
        self.sleep.assert_not_called()

    def test_malformed_json_or_catalog_remains_fatal(self):
        for raw, error in ((b'not-json', GitHubReadError), (b'NaN', GitHubReadError), (b'{}', ValueError)):
            with self.subTest(raw=raw):
                self.run.reset_mock()
                self.run.return_value = self.response(None, raw=raw)
                with self.assertRaises(error):
                    self.execute()
                self.assertEqual(self.stdout.getvalue(), '')
                self.assert_requests([1])
        self.sleep.assert_not_called()

    def test_returned_urls_are_only_validated_never_followed(self):
        wrong_page = release_row(1, 'v9.0.0')
        wrong_page['html_url'] = 'https://attacker.invalid/release'
        wrong_asset = release_row(2, 'v8.0.0')
        wrong_asset['assets'][0]['browser_download_url'] = 'https://attacker.invalid/installer'
        self.run.return_value = self.response([wrong_page, wrong_asset, release_row(3, 'v0.2.1')])
        self.execute()
        self.assertEqual(self.stdout.getvalue(), '0.2.1.526\n')
        self.assert_requests([1])


def make_job(name, identity, steps=(), *, run=RUN, attempt=ATTEMPT, head=HEAD):
    return {'name': name, 'id': identity, 'status': 'completed', 'conclusion': 'success',
            'run_id': run, 'run_attempt': attempt, 'head_sha': head, 'started_at': START, 'completed_at': END,
            'steps': [{'name': step, 'status': 'completed', 'conclusion': 'success'} for step in steps]}


def activity_entry(timestamp, before, after, *, kind='pr_merge'):
    return {'id': 1, 'node_id': 'PSH_fixture', 'before': before, 'after': after, 'ref': 'refs/heads/main',
            'timestamp': timestamp, 'activity_type': kind,
            'actor': {'login': 'gesher-runtime-automation[bot]', 'type': 'Bot'}}


class StubGitHub:
    def __init__(self):
        self.calls = []
        self.tag = {'ref': f'refs/tags/{TAG}', 'object': {'type': 'tag', 'sha': ANNOTATED}}
        self.comparison = {'status': 'ahead', 'base_commit': {'sha': HEAD}, 'merge_base_commit': {'sha': HEAD}}
        self.ci_definition = {'type': 'file', 'path': pub.CI_PATH, 'sha': BLOB}
        # GitHub's log of refs/heads/main updates, newest first, served in
        # pages of activity_page_size with GitHub's rel="next" cursor URL.
        self.activity = [activity_entry('2026-01-18T13:05:00Z', MERGED, MAIN),
                         activity_entry('2026-01-18T12:55:00Z', TIP, MERGED),
                         activity_entry('2026-01-18T12:20:01Z', OLDER, TIP),
                         activity_entry('2026-01-18T10:00:00Z', '2' * 40, OLDER, kind='push')]
        self.activity_page_size = 100
        self.activity_next = None
        self.tip_in_main = {'status': 'ahead', 'base_commit': {'sha': TIP}, 'merge_base_commit': {'sha': TIP}}
        self.ci_at_tip = {'type': 'file', 'path': pub.CI_PATH, 'sha': BLOB}
        self.unavailable = set()
        self.ci_run = {'id': RUN, 'run_attempt': ATTEMPT, 'check_suite_id': SUITE, 'head_sha': HEAD,
                       'name': 'ci', 'workflow_id': pub.CI_ID, 'path': pub.CI_PATH, 'event': 'push',
                       'head_branch': TAG, 'status': 'completed', 'conclusion': 'success',
                       'repository': REPO, 'head_repository': REPO, 'created_at': RUN_CREATED}
        self.issuer_path = pub.PUBLISH_PATH
        self.ci_jobs = [make_job('source-identity', 21, [pub.RELEASE_STEP]),
                        make_job('ci-required', 22), make_job('package', PACKAGE, [pub.UPLOAD_STEP])]
        self.artifact = {
            'name': pub.ARTIFACT_NAME, 'id': ARCHIVE, 'size_in_bytes': 333, 'digest': DIGEST,
            'expired': False, 'created_at': CREATED, 'workflow_run': {
                'id': RUN, 'repository_id': REPOSITORY_ID, 'head_repository_id': REPOSITORY_ID,
                'head_branch': TAG, 'head_sha': HEAD,
            },
        }
        self.releases = []
        self.on_upload = lambda: None
        self.on_patch = lambda: None
        self.patch_mode = 'success'
        self.get_release_unavailable = False
        self.download_called = False
        self.corrupt_checksum = False

    def get(self, endpoint):
        self.calls.append(('GET', endpoint))
        if endpoint in self.unavailable:
            raise GitHubReadError('read unavailable')
        if endpoint == TIP_IN_MAIN:
            return deepcopy(self.tip_in_main)
        if endpoint == CI_AT_TIP:
            return deepcopy(self.ci_at_tip)
        if endpoint == f'{API}/actions/runs/{RUN}':
            return deepcopy(self.ci_run)
        if endpoint == f'{API}/git/ref/tags/{TAG}':
            if self.tag is None:
                raise GitHubReadError('tag deleted')
            return deepcopy(self.tag)
        if endpoint == f'{API}/git/tags/{ANNOTATED}':
            return {'sha': ANNOTATED, 'object': {'type': 'commit', 'sha': HEAD}}
        if endpoint == f'{API}/git/ref/heads/main':
            return {'ref': 'refs/heads/main', 'object': {'sha': MAIN, 'type': 'commit'}}
        if endpoint == f'{API}/compare/{HEAD}...{MAIN}':
            return deepcopy(self.comparison)
        if endpoint in (f'{API}/compare/{MAIN}...{MAIN}', f'{API}/compare/{TIP}...{TIP}'):
            same = endpoint.rsplit('...', 1)[1]
            return {'status': 'identical', 'base_commit': {'sha': same}, 'merge_base_commit': {'sha': same}}
        if endpoint == f'{API}/contents/{pub.CI_PATH}?ref={HEAD}':
            return deepcopy(self.ci_definition)
        if endpoint == f'{API}/actions/runs/{RUN}/artifacts?per_page=100':
            return {'total_count': 1, 'artifacts': [deepcopy(self.artifact)]}
        if endpoint == f'{API}/actions/runs/{PUBLISH_RUN}/attempts/1':
            return {'id': PUBLISH_RUN, 'run_attempt': 1, 'workflow_id': WORKFLOW, 'path': self.issuer_path,
                    'name': pub.PUBLISH_NAME, 'head_branch': 'main', 'head_sha': MAIN, 'event': 'workflow_run',
                    'status': 'completed', 'repository': REPO, 'head_repository': REPO}
        if endpoint == f'{API}/releases?per_page=100&page=1':
            return deepcopy(self.releases)
        if endpoint == f'{API}/releases/{DRAFT}':
            if self.get_release_unavailable:
                raise GitHubReadError('release view unavailable')
            return deepcopy(self.own)
        raise AssertionError(f'Unexpected GET: {endpoint}')

    def page(self, endpoint):
        self.calls.append(('GET', endpoint))
        if endpoint in self.unavailable:
            raise GitHubReadError('read unavailable')
        if endpoint == ACTIVITY:
            index = 0
        else:
            cursor = endpoint.removeprefix(f'{ACTIVITY}&after=cursor-')
            assert cursor != endpoint and cursor.isdigit(), f'Unexpected page: {endpoint}'
            index = int(cursor)
        size = self.activity_page_size
        rows = self.activity[index * size:(index + 1) * size]
        following = None
        if (index + 1) * size < len(self.activity):
            following = (f'https://api.github.com/{API}/activity?ref=refs%2Fheads%2Fmain'
                         f'&per_page=100&after=cursor-{index + 1}')
        if self.activity_next is not None:
            following = self.activity_next
        return deepcopy(rows), following

    def jobs(self, endpoint):
        if endpoint == f'{API}/actions/runs/{RUN}/attempts/{ATTEMPT}/jobs':
            return {'jobs': deepcopy(self.ci_jobs)}
        if endpoint == f'{API}/actions/runs/{PUBLISH_RUN}/attempts/1/jobs':
            return {'jobs': [make_job('publish', 909, [pub.PUBLISH_STEP], run=PUBLISH_RUN, attempt=1, head=MAIN)]}
        raise AssertionError(f'Unexpected jobs endpoint: {endpoint}')

    def job_log(self, job_id):
        assert job_id == 909
        return f'2026-01-18T13:00:00.1234567Z GESHER_RELEASE_DRAFT id={DRAFT} claim={CLAIM}\n'

    @property
    def own(self):
        return next(row for row in self.releases if row['id'] == DRAFT)

    def download(self, identity, digest, directory):
        assert (identity, digest) == (ARCHIVE, DIGEST)
        self.download_called = True
        directory.mkdir()
        installer = directory / installer_name(SOURCE.version)
        installer.write_bytes(PAYLOAD)
        archive = directory / portable_name(SOURCE.version)
        archive.write_bytes(PORTABLE_PAYLOAD)
        checksum = hashlib.sha256(PAYLOAD).hexdigest() if not self.corrupt_checksum else 'b' * 64
        portable_checksum = hashlib.sha256(PORTABLE_PAYLOAD).hexdigest()
        portable_line = f'{portable_checksum}  {archive.name}\r\n'
        (directory / (archive.name + '.sha256')).write_bytes(portable_line.encode('ascii'))
        (directory / pub.CHECKSUM_NAME).write_bytes((f'{checksum}  {installer.name}\r\n' + portable_line).encode('ascii'))

    def mutate(self, method, endpoint, *, body=None, file=None):
        self.calls.append((method, endpoint))
        if method == 'POST' and endpoint == f'{API}/releases':
            assert body['tag_name'] == TAG and body['target_commitish'] == HEAD
            assert body['draft'] and body['generate_release_notes']
            self.add_owned(body['body'])
        elif method == 'POST' and endpoint.startswith(f'https://uploads.github.com/{API}/releases/{DRAFT}/assets?name='):
            assert endpoint.endswith(file.name) and file.is_file()
            self.own['assets'].append(self.asset_row(file.name, file.read_bytes(), False))
            self.on_upload()
        elif method == 'PATCH' and endpoint == f'{API}/releases/{DRAFT}':
            assert body == {'draft': False, 'make_latest': 'true'}
            self.mark_public()
            self.on_patch()
            if self.patch_mode == 'ambiguous':
                raise pub.MutationUnconfirmed('response lost')
            if self.patch_mode == 'unknown':
                self.get_release_unavailable = True
                raise pub.MutationUnconfirmed('response lost')
        else:
            raise AssertionError(f'Unexpected mutation: {method} {endpoint}')
        return deepcopy(self.own)

    def asset_row(self, name, data, public):
        names = [installer_name(SOURCE.version), portable_name(SOURCE.version),
                 portable_name(SOURCE.version) + '.sha256', pub.CHECKSUM_NAME]
        return {'id': 600 + names.index(name), 'name': name, 'state': 'uploaded',
                'size': len(data), 'digest': 'sha256:' + hashlib.sha256(data).hexdigest(),
                'browser_download_url': f"https://github.com/{REPOSITORY}/releases/download/{TAG if public else 'untagged-abc'}/{name}"}

    def add_owned(self, marker):
        row = release_row(DRAFT, TAG, draft=True)
        row.update(author=pub.BOT, name='Gesher 0.2.1', body=marker + '\n\nGenerated release notes', assets=[])
        self.releases.append(row)

    def mark_public(self):
        draft = self.own
        draft['draft'] = False
        draft['published_at'] = END
        for asset in draft['assets']:
            asset['browser_download_url'] = f"https://github.com/{REPOSITORY}/releases/download/{TAG}/{asset['name']}"


class PublisherTests(unittest.TestCase):
    def setUp(self):
        self.api = StubGitHub()
        self.sleep = patch.object(pub.time, 'sleep')
        self.sleep.start()
        self.addCleanup(self.sleep.stop)
        # Keep the local test output focused on assertions. Real publisher
        # logs must include the authenticated receipt.
        emit = patch.object(pub, 'print', create=True)
        self.emit = emit.start()
        self.addCleanup(emit.stop)

    @property
    def mutations(self):
        return [(method, endpoint) for method, endpoint in self.api.calls if method != 'GET']

    def publish(self, trusted=BLOB, source=SOURCE):
        with tempfile.TemporaryDirectory() as root:
            return pub.publish(self.api, source, ISSUER, trusted, Path(root) / 'installer', self.api.download)

    def owned_draft(self, uploads=(), *, public=False):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root) / 'installer'
            self.api.download(ARCHIVE, DIGEST, directory)
            assets = pub.read_payload(directory, SOURCE)
            provenance = {'repository': REPOSITORY_ID, 'tag': TAG, 'head': HEAD, 'tag_object': ANNOTATED,
                          'ci_workflow': pub.CI_ID, 'run': RUN, 'attempt': ATTEMPT, 'package_job': PACKAGE,
                          'artifact': ARCHIVE, 'artifact_digest': DIGEST, 'assets': [item.identity() for item in assets]}
            self.api.add_owned(pub.Claim(PREVIOUS, CLAIM).marker(provenance))
            for index in uploads:
                item = assets[index]
                self.api.own['assets'].append(self.api.asset_row(item.name, item.path.read_bytes(), public))
        if public:
            self.api.mark_public()

    def test_new_annotated_release_publication(self):
        self.assertIn('Publication confirmed', self.publish())
        self.assertFalse(self.api.own['draft'])
        methods = [method for method, _ in self.mutations]
        self.assertEqual(methods, ['POST', 'POST', 'POST', 'POST', 'POST', 'PATCH'])
        self.assertEqual({asset['name'] for asset in self.api.own['assets']},
                         {installer_name(SOURCE.version), portable_name(SOURCE.version),
                          portable_name(SOURCE.version) + '.sha256', pub.CHECKSUM_NAME})
        self.assertRegex(self.emit.call_args.args[0], rf'^GESHER_RELEASE_DRAFT id={DRAFT} claim=[0-9a-f]{{64}}$')
        patch_index = self.api.calls.index(('PATCH', f'{API}/releases/{DRAFT}'))
        self.assertEqual(self.api.calls[patch_index - 1], ('GET', f'{API}/git/ref/tags/{TAG}'))

    def test_lightweight_tag(self):
        self.api.tag['object'] = {'sha': HEAD, 'type': 'commit'}
        self.assertIn('Publication confirmed', self.publish())

    def test_runtime_provenance_stays_inside_ci_artifact(self):
        downloader = self.api.download

        def with_receipt(identity, digest, directory):
            downloader(identity, digest, directory)
            (directory / pub.RUNTIME_PROVENANCE_NAME).write_text('{}', encoding='utf-8')

        self.api.download = with_receipt
        self.assertIn('Publication confirmed', self.publish())
        self.assertEqual({asset['name'] for asset in self.api.own['assets']},
                         {installer_name(SOURCE.version), portable_name(SOURCE.version),
                          portable_name(SOURCE.version) + '.sha256', pub.CHECKSUM_NAME})

    def test_untrusted_or_wrong_workflow_event_and_attempt_fail_without_mutation(self):
        for change in [{'run_attempt': 3}, {'event': 'workflow_dispatch'}, {'event': 'pull_request'},
                       {'workflow_id': 45}, {'head_repository': {'id': 42, 'full_name': 'fork/gesher'}},
                       {'head_branch': 'main'}, {'conclusion': 'failure'},
                       {'created_at': '2026-01-18T12:50:01Z'}]:
            with self.subTest(change=change):
                self.api = StubGitHub()
                self.api.ci_run.update(change)
                with self.assertRaises((pub.ReleaseError, ValueError)):
                    self.publish()
                self.assertFalse(self.api.download_called)
                self.assertEqual(self.mutations, [])

    def test_source_workflow_path_accepts_only_bare_or_exact_verified_tag(self):
        for suffix in ('', f'@{TAG}', f'@refs/tags/{TAG}'):
            with self.subTest(suffix=suffix):
                run = dict(self.api.ci_run, path=pub.CI_PATH + suffix)
                self.assertEqual(pub.Source.from_run(run), SOURCE)
        for path in (pub.PUBLISH_PATH, f'{pub.CI_PATH}@main', f'{pub.CI_PATH}@refs/heads/{TAG}',
                     f'{pub.CI_PATH}@refs/tags/v0.2.2', f'{pub.CI_PATH}@{TAG}@{TAG}', f'{pub.CI_PATH}@'):
            with self.subTest(path=path), self.assertRaisesRegex(pub.ReleaseError, 'source workflow path'):
                pub.Source.from_run(dict(self.api.ci_run, path=path))

    def test_prior_publisher_workflow_path_accepts_only_bare_or_protected_main(self):
        for suffix in ('', '@main', '@refs/heads/main'):
            with self.subTest(suffix=suffix):
                self.api.issuer_path = pub.PUBLISH_PATH + suffix
                PREVIOUS.validate(self.api)
        for path in (pub.CI_PATH, f'{pub.PUBLISH_PATH}@refs/tags/main', f'{pub.PUBLISH_PATH}@release',
                     f'{pub.PUBLISH_PATH}@main@main', f'{pub.PUBLISH_PATH}@'):
            with self.subTest(path=path), self.assertRaisesRegex(pub.ReleaseError, 'canonical protected publisher'):
                self.api.issuer_path = path
                PREVIOUS.validate(self.api)

    def test_trusted_ci_blob_ancestry_and_real_tag_job_required(self):
        for change in ('different-yaml', 'off-main', 'skipped-tag-step', 'bad-required', 'old-package', 'stale-artifact'):
            with self.subTest(change=change):
                self.api = StubGitHub()
                if change == 'different-yaml':
                    self.api.ci_definition['sha'] = ANNOTATED
                elif change == 'off-main':
                    self.api.comparison['status'] = 'diverged'
                elif change == 'skipped-tag-step':
                    self.api.ci_jobs[0]['steps'][0]['conclusion'] = 'skipped'
                elif change == 'bad-required':
                    self.api.ci_jobs[1]['conclusion'] = 'failure'
                elif change == 'old-package':
                    self.api.ci_jobs[2]['run_attempt'] = 1
                else:
                    self.api.artifact['created_at'] = '2026-01-18T12:59:00Z'
                with self.assertRaises(pub.ReleaseError):
                    self.publish()
                self.assertFalse(self.api.download_called)
                self.assertEqual(self.mutations, [])

    def refused_before_download(self, message=pub.CI_NOT_MAIN_AT_TEST, **kwargs):
        with self.assertRaises(pub.ReleaseError) as raised:
            self.publish(**kwargs)
        self.assertEqual(str(raised.exception), message)
        self.assertFalse(self.api.download_called)
        self.assertEqual(self.mutations, [])
        self.assertNotIn(('GET', f'{API}/actions/runs/{RUN}/artifacts?per_page=100'), self.api.calls)

    def ci_reads(self):
        return [endpoint for _, endpoint in self.api.calls
                if endpoint.startswith(f'{API}/activity') or endpoint in (TIP_IN_MAIN, CI_AT_TIP)]

    def test_equal_ci_definition_reads_nothing_more(self):
        self.api.activity = []
        self.assertIn('Publication confirmed', self.publish())
        self.assertEqual(self.ci_reads(), [])

    def test_ci_definition_main_carried_when_ci_ran_is_accepted(self):
        # The v0.4.5 case: protected main merged a ci.yml change (NEWER_BLOB,
        # the publisher's snapshot) after the tag's CI run was created. Main's
        # tip then (TIP) carried the tested definition.
        for when in ('2026-01-18T12:20:01Z', RUN_CREATED):
            with self.subTest(when=when):
                self.api = StubGitHub()
                self.api.activity[2]['timestamp'] = when
                self.assertIn('Publication confirmed', self.publish(trusted=NEWER_BLOB))
                self.assertFalse(self.api.own['draft'])
                calls = self.api.calls
                self.assertEqual(self.ci_reads(), [ACTIVITY, TIP_IN_MAIN, CI_AT_TIP])
                ancestry = calls.index(('GET', f'{API}/compare/{HEAD}...{MAIN}'))
                activity = calls.index(('GET', ACTIVITY))
                in_main = calls.index(('GET', TIP_IN_MAIN))
                at_tip = calls.index(('GET', CI_AT_TIP))
                inventory = calls.index(('GET', f'{API}/actions/runs/{RUN}/artifacts?per_page=100'))
                self.assertTrue(ancestry < activity < in_main < at_tip < inventory
                                < calls.index(('POST', f'{API}/releases')))
                # Neither the release catalog nor any other tag is consulted.
                self.assertFalse(any('/releases' in endpoint or (endpoint.startswith(f'{API}/git/ref/tags/')
                                                                 and endpoint != f'{API}/git/ref/tags/{TAG}')
                                     for _, endpoint in calls[:inventory]))

    def test_main_activity_follows_only_rebuilt_cursor_pages(self):
        self.api.activity_page_size = 1
        self.assertIn('Publication confirmed', self.publish(trusted=NEWER_BLOB))
        self.assertEqual(self.ci_reads(), [ACTIVITY, f'{ACTIVITY}&after=cursor-1', f'{ACTIVITY}&after=cursor-2',
                                           TIP_IN_MAIN, CI_AT_TIP])
        # A force push before the run's creation only set main's tip then.
        self.api = StubGitHub()
        self.api.activity[2]['activity_type'] = 'force_push'
        self.assertIn('Publication confirmed', self.publish(trusted=NEWER_BLOB))

    def test_main_activity_must_reach_the_publisher_head(self):
        # The log's newest updates are missing (eventual consistency or an
        # unlogged kind of update): it starts below the publisher's main, so
        # continuity alone would take an older tip than main had at test time.
        for size in (100, 1):
            with self.subTest(page_size=size):
                self.api = StubGitHub()
                self.api.activity = self.api.activity[1:]
                self.api.activity_page_size = size
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)
        # Main moved again after the publisher started: its own head is first
        # found on a later page, and the walk still accepts.
        self.api = StubGitHub()
        self.api.activity.insert(0, activity_entry('2026-01-18T13:10:00Z', MAIN, '8' * 40))
        self.api.activity_page_size = 1
        self.assertIn('Publication confirmed', self.publish(trusted=NEWER_BLOB))
        self.assertEqual(self.ci_reads(), [ACTIVITY, f'{ACTIVITY}&after=cursor-1', f'{ACTIVITY}&after=cursor-2',
                                           f'{ACTIVITY}&after=cursor-3', TIP_IN_MAIN, CI_AT_TIP])
        # The publisher head is main's tip when the run was created itself.
        self.api = StubGitHub()
        self.api.activity = self.api.activity[2:]
        pub.confirm_ci_workflow(self.api, SOURCE, NEWER_BLOB, TIP)
        self.assertEqual(self.ci_reads(), [ACTIVITY, CI_AT_TIP])
        self.assertIn(('GET', f'{API}/compare/{TIP}...{TIP}'), self.api.calls)
        # The same log, read for another publisher head, never reaches it.
        self.api = StubGitHub()
        with self.assertRaises(pub.ReleaseError) as raised:
            pub.confirm_ci_workflow(self.api, SOURCE, NEWER_BLOB, '8' * 40)
        self.assertEqual(str(raised.exception), pub.CI_NOT_MAIN_AT_TEST)
        self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)

    def test_tested_definition_main_did_not_carry_when_ci_ran_is_refused(self):
        # ANNOTATED: a writer web-edited ci.yml on a branch, tagged that
        # commit, reverted the edit and merged the branch with a merge commit.
        # The tag is in main's history through the merge's second parent, but
        # main's tip when CI was created never carried that definition.
        # OLD_BLOB: main's earlier definition, replaced before the run.
        for tested in (ANNOTATED, OLD_BLOB):
            with self.subTest(tested=tested):
                self.api = StubGitHub()
                self.api.ci_definition['sha'] = tested
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertEqual(self.ci_reads(), [ACTIVITY, TIP_IN_MAIN, CI_AT_TIP])

    def test_tip_outside_publisher_main_history_is_refused(self):
        for change in ({'status': 'diverged'}, {'status': 'behind'}, {'base_commit': {'sha': MAIN}},
                       {'merge_base_commit': {'sha': OLDER}}, {'status': None}):
            with self.subTest(change=change):
                self.api = StubGitHub()
                self.api.tip_in_main.update(change)
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertNotIn(('GET', CI_AT_TIP), self.api.calls)

    def test_forced_deleted_or_recreated_main_after_creation_is_refused(self):
        for index, kind in ((0, 'force_push'), (1, 'force_push'), (0, 'branch_deletion'),
                            (1, 'branch_creation'), (2, 'branch_deletion')):
            with self.subTest(index=index, kind=kind):
                self.api = StubGitHub()
                self.api.activity[index]['activity_type'] = kind
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)

    def test_broken_main_activity_continuity_is_refused(self):
        changes = {
            'gap-above-tip': lambda rows: rows[1].update(after=OLDER),
            'gap-between-newer': lambda rows: rows[0].update(before=TIP),
            'missing-update': lambda rows: rows.pop(1),
            'out-of-order': lambda rows: rows[1].update(timestamp='2026-01-18T13:06:00Z'),
            'zero-before-after-creation': lambda rows: rows[1].update(before='0' * 40),
            'zero-tip': lambda rows: (rows[2].update(after='0' * 40), rows[1].update(before='0' * 40)),
        }
        for name, change in changes.items():
            with self.subTest(change=name):
                self.api = StubGitHub()
                change(self.api.activity)
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)

    def test_no_main_update_at_or_before_creation_within_bound_is_refused(self):
        newer = [activity_entry(f'2026-01-18T13:{59 - index:02}:00Z', f'{index + 10:040x}', f'{index + 9:040x}')
                 for index in range(pub.MAIN_ACTIVITY_PAGES)]
        newer[0]['after'] = MAIN
        newer[-1]['before'] = MERGED
        self.assertEqual(pub.MAIN_ACTIVITY_PAGES, 5)
        cases = {
            'beyond-page-bound': (newer + self.api.activity[1:], 1),
            'history-ends-after-creation': (self.api.activity[:2], 100),
            'empty': ([], 100),
        }
        for name, (rows, size) in cases.items():
            with self.subTest(case=name):
                self.api = StubGitHub()
                self.api.activity = rows
                self.api.activity_page_size = size
                self.refused_before_download(trusted=NEWER_BLOB)
                pages = [endpoint for endpoint in self.ci_reads() if endpoint.startswith(f'{API}/activity')]
                self.assertLessEqual(len(pages), pub.MAIN_ACTIVITY_PAGES)
                self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)

    def test_malformed_main_activity_is_refused(self):
        changes = {
            'other-ref': lambda e: e.update(ref='refs/heads/release'),
            'unknown-kind': lambda e: e.update(activity_type='rename'),
            'no-kind': lambda e: e.pop('activity_type'),
            'bad-after': lambda e: e.update(after=e['after'][:-1]),
            'no-before': lambda e: e.pop('before'),
            'odd-timestamp': lambda e: e.update(timestamp='2026-01-18T12:20:01+00:00'),
            'no-timestamp': lambda e: e.pop('timestamp'),
            'numeric-timestamp': lambda e: e.update(timestamp=1768738801),
        }
        for index in (0, 2):
            for name, change in changes.items():
                with self.subTest(index=index, change=name):
                    self.api = StubGitHub()
                    change(self.api.activity[index])
                    self.refused_before_download(trusted=NEWER_BLOB)
                    self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)
        # An empty page refuses even when GitHub offers another one.
        self.api = StubGitHub()
        self.api.page = lambda endpoint: (self.api.calls.append(('GET', endpoint)), ([], (
            f'https://api.github.com/{API}/activity?ref=refs%2Fheads%2Fmain&per_page=100&after=cursor-1')))[1]
        self.refused_before_download(trusted=NEWER_BLOB)
        self.assertEqual(self.ci_reads(), [ACTIVITY])
        # Main's newest update, already at or before the run's creation, may
        # not leave main deleted.
        for kind in ('push', 'branch_deletion'):
            with self.subTest(newest=kind):
                self.api = StubGitHub()
                self.api.activity = [activity_entry(RUN_CREATED, TIP, '0' * 40, kind=kind)]
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertEqual(self.ci_reads(), [ACTIVITY])
        for rows in ({}, None, 'x', [None], [[]], ['entry']):
            with self.subTest(rows=rows):
                self.api = StubGitHub()
                self.api.page = lambda endpoint, rows=rows: (self.api.calls.append(('GET', endpoint)), (rows, None))[1]
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertNotIn(('GET', TIP_IN_MAIN), self.api.calls)

    def test_unexpected_next_page_url_is_refused_and_never_followed(self):
        base = f'https://api.github.com/{API}/activity'
        for url in (f'http://api.github.com/{API}/activity?ref=refs%2Fheads%2Fmain&per_page=100&after=abc',
                    f'https://attacker.invalid/{API}/activity?ref=refs%2Fheads%2Fmain&per_page=100&after=abc',
                    f'https://api.github.com/repos/fork/gesher/activity?ref=refs%2Fheads%2Fmain&per_page=100&after=abc',
                    f'{base}?ref=refs%2Fheads%2Frelease&per_page=100&after=abc',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=30&after=abc',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&before=abc',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=abc&actor=x',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=abc&after=abd',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=a%26ref%3Dx',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=abc#x',
                    f'{base}?ref=refs%2Fheads%2Fmain&per_page=100&after=' + 'a' * 513,
                    '', 42):
            with self.subTest(url=url):
                self.api = StubGitHub()
                self.api.activity_page_size = 1
                self.api.activity_next = url
                self.refused_before_download(trusted=NEWER_BLOB)
                self.assertEqual(self.ci_reads(), [ACTIVITY])

    def test_main_ci_definition_must_be_the_canonical_file(self):
        for change in ({'type': 'dir'}, {'path': '.github/workflows/other.yml'}, {'sha': BLOB.upper()}, {'sha': None}):
            with self.subTest(change=change):
                self.api = StubGitHub()
                self.api.ci_at_tip.update(change)
                self.refused_before_download(trusted=NEWER_BLOB)

    def test_unavailable_main_ci_reads_are_refused(self):
        # A failed read has its own constant message, distinct from a mismatch.
        self.assertNotEqual(pub.CI_MAIN_AT_TEST_UNREAD, pub.CI_NOT_MAIN_AT_TEST)
        for endpoint in (ACTIVITY, f'{ACTIVITY}&after=cursor-1', TIP_IN_MAIN, CI_AT_TIP):
            with self.subTest(endpoint=endpoint):
                self.api = StubGitHub()
                self.api.activity_page_size = 2
                self.api.unavailable.add(endpoint)
                self.refused_before_download(pub.CI_MAIN_AT_TEST_UNREAD, trusted=NEWER_BLOB)

    def test_run_creation_time_must_be_exact_utc_seconds(self):
        for created in ('2026-01-18T12:50:00+00:00', '2026-01-18T12:50:00.000Z', '2026-01-18 12:50:00Z',
                        '2026-13-18T12:50:00Z', '2026-01-18T12:50:00z', '\u0662026-01-18T12:50:00Z',
                        '2026-01-18T12:50:00Z\n', '', None, 1768740600):
            with self.subTest(created=created):
                with self.assertRaisesRegex(pub.ReleaseError, 'Invalid GitHub timestamp'):
                    pub.Source.from_run(dict(self.api.ci_run, created_at=created))
                source = pub.Source(TAG, HEAD, RUN, ATTEMPT, SUITE, created)
                self.api = StubGitHub()
                self.api.ci_run['created_at'] = created
                self.refused_before_download('Invalid GitHub timestamp', trusted=NEWER_BLOB, source=source)
                self.api = StubGitHub()
                with self.assertRaises(pub.ReleaseError) as raised:
                    pub.confirm_ci_workflow(self.api, source, NEWER_BLOB, MAIN)
                self.assertEqual(str(raised.exception), pub.CI_NOT_MAIN_AT_TEST)
                self.assertEqual(self.ci_reads(), [])
        with self.assertRaises(KeyError):
            pub.Source.from_run({key: value for key, value in self.api.ci_run.items() if key != 'created_at'})

    def test_publisher_head_must_be_an_object_id(self):
        for head in ('', 'main', MAIN.upper(), None):
            with self.subTest(head=head):
                self.api = StubGitHub()
                with self.assertRaises(pub.ReleaseError) as raised:
                    pub.confirm_ci_workflow(self.api, SOURCE, NEWER_BLOB, head)
                self.assertEqual(str(raised.exception), pub.CI_NOT_MAIN_AT_TEST)
                self.assertEqual(self.ci_reads(), [])

    def test_different_ci_definition_off_main_is_refused_before_main_ci_reads(self):
        self.api.comparison['status'] = 'diverged'
        with self.assertRaisesRegex(pub.ReleaseError, 'outside current protected main history'):
            self.publish(trusted=NEWER_BLOB)
        self.assertNotIn(('GET', f'{API}/contents/{pub.CI_PATH}?ref={HEAD}'), self.api.calls)
        self.assertEqual(self.ci_reads(), [])
        self.assertFalse(self.api.download_called)
        self.assertEqual(self.mutations, [])

    def test_tested_ci_definition_must_be_the_canonical_file(self):
        for change in ({'type': 'dir'}, {'path': '.github/workflows/other.yml'}, {'sha': 'not-an-oid'}):
            with self.subTest(change=change):
                self.api = StubGitHub()
                self.api.ci_definition.update(change)
                self.refused_before_download('Tested CI definition is not the canonical workflow file')
                self.assertEqual(self.ci_reads(), [])

    def test_manual_or_forged_draft_is_untouched(self):
        self.api.releases.append(release_row(DRAFT, TAG, draft=True))
        with self.assertRaisesRegex(pub.ReleaseError, 'publisher marker'):
            self.publish()
        self.assertEqual(self.mutations, [])
        self.api = StubGitHub()
        self.owned_draft()
        self.api.job_log = lambda _: f'GESHER_RELEASE_DRAFT id={DRAFT + 1} claim={CLAIM}\n'
        with self.assertRaisesRegex(pub.ReleaseError, 'authenticated publisher receipt'):
            self.publish()
        self.assertEqual(self.mutations, [])

    def test_resume_only_uploads_missing_assets(self):
        self.owned_draft((0,))
        self.assertIn('Publication confirmed', self.publish())
        self.assertEqual(self.mutations, [
            ('POST', f'https://uploads.github.com/{API}/releases/{DRAFT}/assets?name={portable_name(SOURCE.version)}'),
            ('POST', f'https://uploads.github.com/{API}/releases/{DRAFT}/assets?name={portable_name(SOURCE.version)}.sha256'),
            ('POST', f'https://uploads.github.com/{API}/releases/{DRAFT}/assets?name=SHA256SUMS.txt'),
            ('PATCH', f'{API}/releases/{DRAFT}'),
        ])

    def test_mismatching_existing_asset_or_provenance_is_untouched(self):
        self.owned_draft((0,))
        self.api.own['assets'][0]['digest'] = DIGEST
        with self.assertRaisesRegex(pub.ReleaseError, 'does not match'):
            self.publish()
        self.assertEqual(self.mutations, [])
        self.api = StubGitHub()
        self.owned_draft()
        self.api.own['body'] = self.api.own['body'].replace('"attempt":2', '"attempt":1')
        with self.assertRaisesRegex(pub.ReleaseError, 'does not match'):
            self.publish()
        self.assertEqual(self.mutations, [])

    def test_payload_checksum_failure_leaves_releases_untouched(self):
        self.api.corrupt_checksum = True
        with self.assertRaisesRegex(pub.ReleaseError, 'does not match'):
            self.publish()
        self.assertEqual(self.mutations, [])

    def test_portable_payload_failures_leave_releases_untouched(self):
        for problem in ('missing', 'bytes', 'individual-checksum', 'combined-checksum', 'wrong-version', 'extra'):
            with self.subTest(problem=problem):
                self.api = StubGitHub()
                download = self.api.download
                def corrupt(identity, digest, directory):
                    download(identity, digest, directory)
                    archive = directory / portable_name(SOURCE.version)
                    if problem == 'missing':
                        archive.unlink()
                    elif problem == 'bytes':
                        archive.write_bytes(PORTABLE_PAYLOAD + b'changed')
                    elif problem == 'individual-checksum':
                        (directory / (archive.name + '.sha256')).write_bytes(b'wrong\n')
                    elif problem == 'combined-checksum':
                        checksum = directory / pub.CHECKSUM_NAME
                        checksum.write_bytes(checksum.read_bytes().splitlines()[0] + b'\n')
                    elif problem == 'wrong-version':
                        archive.rename(directory / 'gesher-0.2.2-portable.zip')
                    else:
                        (directory / 'unverified.zip').write_bytes(PORTABLE_PAYLOAD)
                self.api.download = corrupt
                with self.assertRaises(pub.ReleaseError):
                    self.publish()
                self.assertEqual(self.mutations, [])

    def test_tag_moved_or_deleted_after_upload_leaves_draft(self):
        for updated in (None, {'ref': f'refs/tags/{TAG}', 'object': {'type': 'commit', 'sha': MAIN}}):
            with self.subTest(updated=updated):
                self.api = StubGitHub()
                self.api.on_upload = lambda: setattr(self.api, 'tag', updated)
                with self.assertRaises((GitHubReadError, pub.ReleaseError)):
                    self.publish()
                self.assertTrue(self.api.own['draft'])
                self.assertNotIn('PATCH', [method for method, _ in self.mutations])

    def test_newer_release_during_upload_prevents_publication(self):
        self.api.on_upload = lambda: self.api.releases.append(release_row(901 + len(self.api.releases), 'v0.3.0'))
        with self.assertRaisesRegex(pub.ReleaseError, 'newer'):
            self.publish()
        self.assertTrue(self.api.own['draft'])
        self.assertNotIn('PATCH', [method for method, _ in self.mutations])

    def test_ambiguous_patch_reconciles_exact_release_independent_of_latest(self):
        self.api.patch_mode = 'ambiguous'
        self.api.on_patch = lambda: self.api.releases.append(release_row(901, 'v0.3.0'))
        self.assertIn('Publication confirmed', self.publish())
        self.assertFalse(self.api.own['draft'])
        self.assertEqual([method for method, _ in self.mutations].count('PATCH'), 1)

    def test_ambiguous_patch_with_unavailable_postflight_reports_uncertainty(self):
        self.api.patch_mode = 'unknown'
        with self.assertRaisesRegex(pub.ReleaseError, f'Publication outcome uncertain after PATCH for release {DRAFT}'):
            self.publish()
        self.assertFalse(self.api.own['draft'])
        self.assertEqual([method for method, _ in self.mutations].count('PATCH'), 1)

    def test_public_mismatching_assets_report_actual_publication(self):
        self.api.on_patch = lambda: self.api.own['assets'][0].update(digest=DIGEST)
        with self.assertRaisesRegex(pub.PublicAssetsUnconfirmed, f'Release {DRAFT} is public'):
            self.publish()
        self.assertFalse(self.api.own['draft'])
        self.assertEqual([method for method, _ in self.mutations].count('PATCH'), 1)

    def test_tag_change_after_patch_reports_actual_publication(self):
        self.api.on_patch = lambda: self.api.tag.update(object={'type': 'commit', 'sha': MAIN})
        with self.assertRaisesRegex(pub.ReleaseError, f'Release {DRAFT} was published, but its tag'):
            self.publish()
        self.assertFalse(self.api.own['draft'])

    def test_exact_published_release_is_idempotent_after_newer_release(self):
        self.owned_draft((0, 1, 2, 3), public=True)
        self.api.releases.append(release_row(901, 'v0.3.0'))
        self.assertIn('Publication already confirmed', self.publish())
        self.assertEqual(self.mutations, [])


class E2eRuntimeProvenanceWorkflowContract(unittest.TestCase):
    """The e2e job must keep verifying installed-runtime provenance."""

    @staticmethod
    def e2e_job():
        text = (Path(__file__).resolve().parents[2] / '.github/workflows/ci.yml').read_text(encoding='utf-8')
        lines = text.splitlines()
        start = lines.index('  e2e:')
        end = next((i for i in range(start + 1, len(lines)) if re.fullmatch(r'  [A-Za-z0-9_-]+:', lines[i])), len(lines))
        return chr(10).join(lines[start:end])

    def test_e2e_job_requires_runtime_provenance(self):
        job = self.e2e_job()
        runner = [line for line in job.splitlines() if 'tests/e2e/run-e2e.ps1' in line]
        self.assertEqual(len(runner), 1)
        self.assertRegex(runner[0], r'\s-RequireRuntimeProvenance(\s|$)')
        coverage = [line for line in job.splitlines() if 'tests/e2e/coverage.py' in line]
        self.assertEqual(len(coverage), 1)
        self.assertRegex(coverage[0], r'\s--installer-dir\s+installer(\s|$)')
        self.assertRegex(coverage[0], r'\s--installed-runtime\s+\S+')
        self.assertIn('python tests/e2e/test_runtime_provenance.py', job)

    def test_web3_log_upload_matches_the_query_script_layout(self):
        root = Path(__file__).resolve().parents[2]
        text = (root / '.github/workflows/ci.yml').read_text(encoding='utf-8')
        script = (root / 'tests/windows/run-web3-query-component.ps1').read_text(encoding='utf-8')
        # Derive what the script writes: its root, files written directly under it,
        # explicit GESHER_LOGS directories and the default `logs` next to ANDROID_DATA.
        root_name = re.search(r'\$root = Join-Path \$env:RUNNER_TEMP "(web3-query-component-)\$env:GITHUB_RUN_ID"', script)
        self.assertIsNotNone(root_name)
        expected = set()
        if re.search(r'Join-Path \$root "[^"]*\.log"|Join-Path \$root \'[^\']*\.log\'', script):
            expected.add('*.log')
        expected.update(m + '/**' for m in re.findall(r'\$env:GESHER_LOGS = NoDrive "\$root/([\w-]+)"', script))
        data_dirs = re.findall(r'\$env:ANDROID_DATA = NoDrive "\$root/([\w-]+)"', script)
        explicit_for = {re.sub(r'^logs', 'data', d) for d in re.findall(
            r'\$env:GESHER_LOGS = NoDrive "\$root/([\w-]+)"', script)}
        if any(d not in explicit_for for d in data_dirs):
            expected.add('logs/**')   # Device.java: default logs directory next to ANDROID_DATA
        # The shared real Web3 track publishes its native-asset derivation
        # evidence beside the derived APK. Derive its exact bounded layout,
        # rather than permitting arbitrary uploads below the test root.
        track = (root / 'tests/windows/tracks/54-web3.ps1').read_text(encoding='utf-8')
        fixture = re.search(r"\$web3NativeFixture = Join-Path \$root \('([^']+)' \+ \[guid\]::NewGuid\(\)\.ToString\('N'\)\)", track)
        evidence = re.search(r"\$web3NativeEvidence = Join-Path \$web3NativeFixture '([^']+)'", track)
        self.assertIsNotNone(fixture)
        self.assertIsNotNone(evidence)
        self.assertIn('tracks/54-web3.ps1', script)
        expected.add(fixture[1] + '*/' + evidence[1])
        self.assertGreaterEqual(len(expected), 4, expected)
        uploaded = set(re.findall(
            r'\$\{\{ runner\.temp \}\}/' + root_name[1] + r'\$\{\{ github\.run_id \}\}/(\S+)', text))
        self.assertEqual(uploaded, expected)

    def test_default_web3_network_upload_matches_its_fresh_driver_and_shared_track(self):
        root = Path(__file__).resolve().parents[2]
        text = (root / '.github/workflows/ci.yml').read_text(encoding='utf-8')
        driver = (root / 'tests/windows/run-web3-default-network.ps1').read_text(encoding='utf-8')
        track = (root / 'tests/windows/tracks/54-web3.ps1').read_text(encoding='utf-8')
        root_name = re.search(r'\$root = Join-Path \$env:RUNNER_TEMP "(web3-default-network-)\$env:GITHUB_RUN_ID"', driver)
        self.assertIsNotNone(root_name)
        self.assertIn('-DefaultNetworkOnly', driver)
        self.assertIn("Join-Path $Dir 'dalvikvm.exe'", driver)
        self.assertIn("$role.test_hook_compiled -ne $false", driver)
        fixture = re.search(r"\$web3NativeFixture = Join-Path \$root \('([^']+)' \+ \[guid\]::NewGuid\(\)\.ToString\('N'\)\)", track)
        evidence = re.search(r"\$web3NativeEvidence = Join-Path \$web3NativeFixture '([^']+)'", track)
        self.assertIsNotNone(fixture)
        self.assertIsNotNone(evidence)
        expected = {'logs/**', fixture[1] + '*/' + evidence[1]}
        expected.update(m + '/**' for m in re.findall(r'\$env:GESHER_LOGS = NoDrive "\$root/([\w-]+)"', track))
        uploaded = set(re.findall(
            r'\$\{\{ runner\.temp \}\}/' + root_name[1] + r'\$\{\{ github\.run_id \}\}/(\S+)', text))
        self.assertEqual(uploaded, expected)

    def test_package_job_captures_the_receipt_it_uploads(self):
        text = (Path(__file__).resolve().parents[2] / '.github/workflows/ci.yml').read_text(encoding='utf-8')
        self.assertIn('tests/e2e/runtime_provenance.py capture', text)
        self.assertIn('installer/gesher-runtime-provenance.json', text)


if __name__ == '__main__':
    unittest.main()
