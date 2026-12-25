"""Offline regressions for the weekly microG release update (tools/ci/microg_release.py)."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import unittest
from unittest import mock

import microg_release as mr

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / '.github/workflows/microg-release-check.yml'
OLD = mr.Release('v0.3.19.252432', 'com.google.android.gms-252432038.apk', 'com.android.vending-85222538.apk')
NEW = mr.Release('v0.3.20.252432', 'com.google.android.gms-252432040.apk', 'com.android.vending-85222540.apk')
SIGNER = '9bd06727e62796c0130eb6dab39b73157451582cbd138e86c468acc395d14165'
# The files and the number of lines #937 changed for a release move.
EDITED_LINES = {
    'tools/package/gesher.iss': 3,
    'tools/package/gesher-app-microg.ps1': 3,
    'tools/i18n/messages.json': 2,
    'tools/package/ui-messages.json': 2,
    'tools/package/ui-messages.iss': 2,
    'app/java/com/gesher/app/locale/UiMessages.java': 1,
    'compat/locale/ui_messages.h': 1,
}


def api_release(release, extra=(), **fields):
    names = [release.gms_asset, release.vending_asset, *extra]
    data = {'tag_name': release.tag, 'draft': False, 'prerelease': False,
            'assets': [{'name': name, 'browser_download_url': f'{mr.DOWNLOAD}{release.tag}/{name}'}
                       for name in names]}
    data.update(fields)
    return data


def generate(root):
    """Write what tools/i18n/generate.py makes of root's catalog into root."""
    spec = importlib.util.spec_from_file_location('fixture_generate', root / 'tools/i18n/generate.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.ROOT, module.CATALOG = root, root / mr.CATALOG
    for path, content in module.outputs().items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding='utf-8', newline='\n')


class Fixture:
    """A repository copy holding only what a release move reads and writes.

    The pinned files and the message catalog are the repository's own; the
    generated message files are made by the repository's generator, as CI's
    translation check requires, so the fixture needs no network and no build.
    """

    def __init__(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        for relative in (mr.ISS, mr.HELPER, mr.CATALOG, 'tools/i18n/generate.py'):
            (self.root / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / relative, self.root / relative)
        generate(self.root)
        spoofing = self.root / mr.SPOOFING
        spoofing.parent.mkdir(parents=True, exist_ok=True)
        spoofing.write_text('public final class GmsSignatureSpoofing {\n'
                            '    public static final String MICROG_CERT_SHA256 =\n'
                            f'            "{SIGNER}";\n}}\n', encoding='utf-8')
        self.before = self.snapshot()

    def snapshot(self):
        return {relative: (self.root / relative).read_text(encoding='utf-8') for relative in EDITED_LINES}

    def close(self):
        self.temp.cleanup()


class TagTests(unittest.TestCase):
    def test_versions_compare_numerically_by_every_part(self):
        self.assertTrue(mr.is_newer('v0.3.20.252432', 'v0.3.19.252432'))
        self.assertTrue(mr.is_newer('v0.3.19.260000', 'v0.3.19.252432'))
        self.assertTrue(mr.is_newer('v0.10.0.1', 'v0.9.99.999999'))
        self.assertTrue(mr.is_newer('v1.0.0.0', 'v0.99.99.999999'))
        self.assertFalse(mr.is_newer('v0.3.19.252432', 'v0.3.19.252432'))
        self.assertFalse(mr.is_newer('v0.3.17.252432', 'v0.3.19.252432'))
        self.assertEqual(mr.display_version('v0.3.19.252432'), '0.3.19')

    def test_malformed_tags_are_refused(self):
        for tag in ('', None, 42, '0.3.19.252432', 'v0.3.19', 'v0.3.19.252432.1', 'v0.3.19.252432-beta',
                    'v01.3.19.252432', 'v0.3.19.0252432', 'V0.3.19.252432', 'v0.3.19.252432\n',
                    ' v0.3.19.252432', 'v0.3.19.252432/../main', 'v0.3.19.25243２', 'v0.3.1e9.1'):
            with self.subTest(tag=tag), self.assertRaises(mr.ReleaseError):
                mr.parse_tag(tag)

    def test_a_malformed_latest_tag_is_never_compared_or_applied(self):
        with tempfile.TemporaryDirectory() as temp:
            saved = Path(temp) / 'latest.json'
            saved.write_text(json.dumps(api_release(NEW, tag_name='v0.3.20-beta')), encoding='utf-8')
            for argv in (['--check'], ['--apply', 'v0.3.20.252432'], ['--apply', 'v0.3.20-beta']):
                with self.subTest(argv=argv), contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(mr.main(argv + ['--release-json', str(saved)]), 1)
                self.assertIn('Not a microG release tag', err.getvalue())


class ReleaseAnswerTests(unittest.TestCase):
    def test_only_the_plain_gmscore_and_companion_apks_are_taken(self):
        extra = ['com.google.android.gms-252432040-hw.apk', 'com.android.vending-85222540-hw.apk',
                 'com.google.android.gms-252432040.apk.asc', 'GmsCore-sources.zip']
        self.assertEqual(mr.release_from_api(api_release(NEW, extra)), NEW)

    def test_unexpected_releases_and_assets_are_refused(self):
        cases = {
            'draft': api_release(NEW, draft=True),
            'prerelease': api_release(NEW, prerelease=True),
            'no companion': api_release(NEW._replace(vending_asset='x.apk')),
            'two gmscore': api_release(NEW, ['com.google.android.gms-252432041.apk']),
            'foreign url': {**api_release(NEW), 'assets': [
                {'name': NEW.gms_asset, 'browser_download_url': f'https://example.invalid/{NEW.gms_asset}'},
                {'name': NEW.vending_asset, 'browser_download_url': NEW.url(NEW.vending_asset)}]},
            'other tag url': {**api_release(NEW), 'assets': [
                {'name': NEW.gms_asset, 'browser_download_url': OLD.url(NEW.gms_asset)},
                {'name': NEW.vending_asset, 'browser_download_url': NEW.url(NEW.vending_asset)}]},
            'not an object': [],
        }
        for name, data in cases.items():
            with self.subTest(case=name), self.assertRaises(mr.ReleaseError):
                mr.release_from_api(data)


class ApplyTests(unittest.TestCase):
    def setUp(self):
        self.fixture = Fixture()
        self.root = self.fixture.root
        self.assertEqual(mr.pinned_release(self.root), mr.Pinned(*OLD),
                         'The repository pins another release: update OLD in this test')

    def tearDown(self):
        self.fixture.close()

    def test_a_release_move_edits_exactly_the_lines_937_edited(self):
        changed = mr.apply(self.root, NEW)
        self.assertEqual(set(changed), set(EDITED_LINES))
        after = self.fixture.snapshot()
        substitutions = [(OLD.tag, NEW.tag), (OLD.gms_asset, NEW.gms_asset),
                         (OLD.vending_asset, NEW.vending_asset), ('version 0.3.19', 'version 0.3.20'),
                         ('לגרסה 0.3.19', 'לגרסה 0.3.20'),
                         (r'\u05d4 0.3.19', r'\u05d4 0.3.20')]
        for relative, count in EDITED_LINES.items():
            with self.subTest(file=relative):
                old_lines = self.fixture.before[relative].split('\n')
                new_lines = after[relative].split('\n')
                self.assertEqual(len(old_lines), len(new_lines))
                pairs = [(o, n) for o, n in zip(old_lines, new_lines) if o != n]
                self.assertEqual(len(pairs), count)
                for old, new in pairs:
                    for before, replacement in substitutions:
                        old = old.replace(before, replacement)
                    self.assertEqual(old, new)
                    self.assertNotIn('0.3.19', new)
        self.assertEqual(mr.pinned_release(self.root), mr.Pinned(*NEW))
        mr.check_generated(self.root)

    def test_the_same_release_is_a_no_op(self):
        self.assertEqual(mr.apply(self.root, OLD), [])
        self.assertEqual(self.fixture.snapshot(), self.fixture.before)
        saved = self.root / 'latest.json'
        saved.write_text(json.dumps(api_release(OLD)), encoding='utf-8')
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(mr.main(['--root', str(self.root), '--check', '--release-json', str(saved)]), 0)
            self.assertEqual(mr.main(['--root', str(self.root), '--apply', OLD.tag, '--release-json', str(saved)]), 0)
        self.assertIn('not newer', out.getvalue())
        self.assertIn('already pinned', out.getvalue())
        self.assertEqual(self.fixture.snapshot(), self.fixture.before)

    def test_an_older_release_or_a_changed_asset_list_is_refused_without_edits(self):
        for release in (mr.Release('v0.3.17.252432', 'com.google.android.gms-252432034.apk',
                                   'com.android.vending-84022634.apk'),
                        OLD._replace(gms_asset='com.google.android.gms-252432039.apk'),
                        NEW._replace(vending_asset='com.android.vending-1.apk.exe')):
            with self.subTest(release=release), self.assertRaises(mr.ReleaseError):
                mr.apply(self.root, release)
            self.assertEqual(self.fixture.snapshot(), self.fixture.before)

    def test_a_failed_edit_restores_every_file(self):
        ui = self.root / 'tools/package/ui-messages.iss'
        ui.write_text(ui.read_text(encoding='utf-8').replace('version 0.3.19', 'version 0.3.18'), encoding='utf-8')
        before = self.fixture.snapshot()
        with self.assertRaises(mr.ReleaseError):
            mr.apply(self.root, NEW)
        self.assertEqual(self.fixture.snapshot(), before)

    def test_generated_files_that_disagree_with_the_catalog_are_restored(self):
        header = self.root / 'compat/locale/ui_messages.h'
        header.write_text(header.read_text(encoding='utf-8').replace('to version 0.3.19', 'to version 0.3.19 '),
                          encoding='utf-8')
        before = self.fixture.snapshot()
        with self.assertRaisesRegex(mr.ReleaseError, 'Generated messages disagree'):
            mr.apply(self.root, NEW)
        self.assertEqual(self.fixture.snapshot(), before)

    def test_setup_and_helper_must_pin_the_same_release(self):
        helper = self.root / mr.HELPER
        helper.write_text(helper.read_text(encoding='utf-8').replace(OLD.tag, 'v0.3.18.252432'), encoding='utf-8')
        with self.assertRaisesRegex(mr.ReleaseError, 'pins'):
            mr.pinned_release(self.root)

    def test_cli_check_and_apply_write_outputs_body_and_message(self):
        saved = self.root / 'latest.json'
        saved.write_text(json.dumps(api_release(NEW, ['com.google.android.gms-252432040-hw.apk'])), encoding='utf-8')
        output = self.root / 'github_output'
        body, message = self.root / 'body.md', self.root / 'message.txt'
        env = {**os.environ, 'GITHUB_OUTPUT': str(output)}
        with mock.patch.dict(os.environ, env, clear=True), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(mr.main(['--root', str(self.root), '--check', '--release-json', str(saved)]), 0)
            self.assertEqual(mr.main(['--root', str(self.root), '--apply', NEW.tag, '--release-json', str(saved),
                                      '--pr-body', str(body), '--commit-message', str(message)]), 0)
        self.assertEqual(output.read_text(encoding='utf-8').splitlines(),
                         [f'latest={NEW.tag}', f'pinned={OLD.tag}', 'newer=true', 'changed=true'])
        self.assertEqual(mr.pinned_release(self.root), mr.Pinned(*NEW))
        text = body.read_text(encoding='utf-8') + message.read_text(encoding='utf-8')
        self.assertTrue(message.read_text(encoding='utf-8').startswith(f'deps(microg): move the bundled microG to {NEW.tag}\n\n'))
        self.assertIn(NEW.gms_asset, text)
        self.assertNotIn('Fixes #', text)
        # The bot's words name no assistant or vendor, and ask for no merge label.
        self.assertIsNone(re.search(r'\bAI\b|claude|anthropic|automerge', text, re.IGNORECASE))

    def test_downloads_are_hashed_and_signer_checked(self):
        sys.path.insert(0, str(ROOT / 'tools'))
        import pinned_download  # pylint: disable=import-outside-toplevel
        fetched, checked = [], []
        def fetch(urls, timeout, label):
            fetched.append(urls)
            return label.encode()
        with mock.patch.object(pinned_download, 'fetch', fetch), \
                mock.patch.object(mr, 'verify_signer', lambda tool, apk, expected: checked.append((apk.name, expected))):
            assets = mr.download(NEW, self.root / 'apks', 'apksigner', self.root)
        self.assertEqual(fetched, [[NEW.url(NEW.gms_asset)], [NEW.url(NEW.vending_asset)]])
        self.assertEqual(checked, [(NEW.gms_asset, SIGNER), (NEW.vending_asset, SIGNER)])
        self.assertEqual([a['sha256'] for a in assets],
                         [hashlib.sha256(NEW.gms_asset.encode()).hexdigest(),
                          hashlib.sha256(NEW.vending_asset.encode()).hexdigest()])
        body = mr.pr_body(mr.Pinned(*OLD), NEW, assets)
        self.assertIn(assets[0]['sha256'], body)
        self.assertIn('single signer', body)

    def test_cli_refuses_a_tag_other_than_the_latest(self):
        saved = self.root / 'latest.json'
        saved.write_text(json.dumps(api_release(NEW)), encoding='utf-8')
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(mr.main(['--root', str(self.root), '--apply', 'v0.3.21.252432',
                                      '--release-json', str(saved)]), 1)
        self.assertIn('latest release is v0.3.20.252432', err.getvalue())
        self.assertEqual(self.fixture.snapshot(), self.fixture.before)


class SignerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.dir = Path(self.temp.name)
        self.apk = self.dir / 'asset.apk'
        self.apk.write_bytes(b'fixture')

    def tearDown(self):
        self.temp.cleanup()

    def fake_apksigner(self, stdout, code=0):
        script = self.dir / 'apksigner'
        script.write_text(f'#!{sys.executable}\nimport sys\nsys.stdout.write({stdout!r})\nsys.exit({code})\n',
                          encoding='utf-8')
        script.chmod(script.stat().st_mode | stat.S_IXUSR)
        return str(script)

    @unittest.skipUnless((ROOT / mr.SPOOFING).exists(), 'sparse checkout without app sources')
    def test_the_official_signer_digest_is_read_from_production_code(self):
        self.assertEqual(mr.official_signer(ROOT), SIGNER)

    def test_only_a_single_official_signer_passes(self):
        one = f'Signer #1 certificate DN: CN=microG\nSigner #1 certificate SHA-256 digest: {SIGNER}\n'
        mr.verify_signer(self.fake_apksigner(one), self.apk, SIGNER)
        other = 'a' * 64
        cases = {
            'other signer': (f'Signer #1 certificate SHA-256 digest: {other}\n', 0),
            'two signers': (one + f'Signer #2 certificate SHA-256 digest: {SIGNER}\n', 0),
            'no signer': ('Verifies\n', 0),
            'rejected': (one, 1),
        }
        for name, (stdout, code) in cases.items():
            with self.subTest(case=name), self.assertRaises(mr.ReleaseError):
                mr.verify_signer(self.fake_apksigner(stdout, code), self.apk, SIGNER)


class ExistingPrTests(unittest.TestCase):
    """Any same-repository PR for the release branch stops the run; a fork's does not."""

    @staticmethod
    def pr(number, state, cross=False):
        return {'number': number, 'state': state, 'isCrossRepository': cross}

    def decide(self, prs):
        with tempfile.TemporaryDirectory() as temp:
            answer, output = Path(temp, 'prs.json'), Path(temp, 'output')
            answer.write_text(json.dumps(prs), encoding='utf-8')
            with mock.patch.dict(os.environ, {'GITHUB_OUTPUT': str(output)}), \
                    contextlib.redirect_stdout(io.StringIO()) as printed:
                code = mr.main(['--existing-prs', str(answer), '--branch', 'deps/microg-v0.3.20.252432'])
            self.assertEqual(code, 0)
            return output.read_text(encoding='utf-8'), printed.getvalue()

    def test_a_same_repository_pr_in_any_state_skips(self):
        for state in ('OPEN', 'MERGED', 'CLOSED'):
            with self.subTest(state=state):
                self.assertEqual(mr.existing_prs([self.pr(5, state)]), [f'#5 {state}'])
                output, printed = self.decide([self.pr(5, state)])
                self.assertEqual(output, 'skip=true\n')
                self.assertIn(f'deps/microg-v0.3.20.252432 already has #5 {state}', printed)

    def test_only_fork_prs_or_none_proceed(self):
        for prs in ([], [self.pr(7, 'OPEN', cross=True), self.pr(8, 'CLOSED', cross=True)]):
            with self.subTest(prs=prs):
                self.assertEqual(mr.existing_prs(prs), [])
                self.assertEqual(self.decide(prs), ('skip=false\n', ''))

    def test_a_fork_pr_does_not_hide_the_repository_pr(self):
        prs = [self.pr(7, 'OPEN', cross=True), self.pr(9, 'CLOSED')]
        self.assertEqual(mr.existing_prs(prs), ['#9 CLOSED'])

    def test_an_unexpected_answer_fails_instead_of_proceeding(self):
        for prs in ({}, [{'number': 1, 'state': 'OPEN'}], [{'number': '1', 'state': 'OPEN', 'isCrossRepository': False}],
                    [{'number': 1, 'state': 'OPEN', 'isCrossRepository': 'false'}]):
            with self.subTest(prs=prs):
                with self.assertRaises(mr.ReleaseError):
                    mr.existing_prs(prs)
        with tempfile.TemporaryDirectory() as temp:
            answer, output = Path(temp, 'prs.json'), Path(temp, 'output')
            answer.write_text('{}', encoding='utf-8')
            with mock.patch.dict(os.environ, {'GITHUB_OUTPUT': str(output)}), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(mr.main(['--existing-prs', str(answer)]), 1)
            self.assertFalse(output.exists())


@unittest.skipUnless(importlib.util.find_spec('yaml'), 'PyYAML is not installed')
class WorkflowTests(unittest.TestCase):
    def setUp(self):
        import yaml  # pylint: disable=import-outside-toplevel
        self.text = WORKFLOW.read_text(encoding='utf-8')
        self.doc = yaml.safe_load(self.text)

    def test_weekly_and_manual_runs_with_a_read_only_workflow_token(self):
        events = self.doc[True]
        self.assertEqual(set(events), {'schedule', 'workflow_dispatch'})
        minute, hour, day, month, weekday = events['schedule'][0]['cron'].split()
        self.assertTrue(minute.isdigit() and hour.isdigit() and weekday.isdigit())
        self.assertEqual((day, month), ('*', '*'))
        self.assertEqual(self.doc['permissions'], {'contents': 'read'})
        self.assertEqual(set(self.doc['jobs']), {'update'})
        self.assertNotIn('permissions', self.doc['jobs']['update'])

    def test_writes_use_the_existing_app_with_only_contents_and_pull_requests(self):
        steps = self.doc['jobs']['update']['steps']
        tokens = [step for step in steps if 'create-github-app-token' in step.get('uses', '')]
        self.assertEqual(len(tokens), 1)
        self.assertEqual(tokens[0]['uses'],
                         'actions/create-github-app-token@fee1f7d63c2ff003460e3d139729b119787bc349')
        self.assertEqual(tokens[0]['with'], {'app-id': '${{ vars.GESHER_BOT_APP_ID }}',
                                             'private-key': '${{ secrets.GESHER_BOT_PRIVATE_KEY }}',
                                             'owner': '${{ github.repository_owner }}',
                                             'repositories': '${{ steps.repo.outputs.name }}',
                                             'permission-contents': 'write',
                                             'permission-pull-requests': 'write'})
        secrets = set(re.findall(r'secrets\.([A-Za-z0-9_]+)', self.text))
        self.assertEqual(secrets, {'GESHER_BOT_PRIVATE_KEY'})
        checkout = steps[0]
        self.assertEqual(checkout['with']['persist-credentials'], False)

    def test_the_pr_is_never_labeled_approved_or_merged_here(self):
        runs = '\n'.join(step.get('run', '') for step in self.doc['jobs']['update']['steps'])
        for forbidden in ('--label', 'automerge', 'gh pr review', 'gh pr merge', '--approve',
                          'gh pr edit', 'push --force', 'push -f'):
            self.assertNotIn(forbidden, runs)
        self.assertIn('gh pr create', runs)
        self.assertIsNone(re.search(r'\bAI\b|claude|anthropic', self.text, re.IGNORECASE))
        # Untrusted release data reaches scripts only through validated outputs in env.
        for step in self.doc['jobs']['update']['steps']:
            self.assertNotIn('${{', step.get('run', ''))

    def test_any_same_repository_pr_for_the_release_stops_the_run(self):
        steps = {step.get('id'): step for step in self.doc['jobs']['update']['steps']}
        run = steps['existing']['run']
        self.assertIn('--state all', run)
        self.assertIn('--json number,state,isCrossRepository', run)
        self.assertIn('microg_release.py --existing-prs', run)
        self.assertIn("steps.existing.outputs.skip == 'false'", steps['apply']['if'])


if __name__ == '__main__':
    unittest.main()
