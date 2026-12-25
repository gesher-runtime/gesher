#!/usr/bin/env python3
"""Find a newer official microG release and move the bundled release to it.

Setup (tools/package/gesher.iss) and gesher-app-microg.ps1 -AutoDownload pin one
microG GmsCore release: its tag, the GmsCore and Companion asset URLs, and the
installer's "update to version X.Y.Z" text. A release change edits exactly the
places #937 edited for v0.3.17 -> v0.3.19:

* gesher.iss: MicrogRelease and the two GmsCore release download URLs;
* gesher-app-microg.ps1: $microgRelease and the two asset file names;
* tools/i18n/messages.json's setup_microg_update text, and the four files
  tools/i18n/generate.py produces from it (UiMessages.java, ui_messages.h,
  ui-messages.iss, ui-messages.json).

No release file hash is pinned in the repository: Setup, the helper and startup
accept an APK by its verified official microG signer. --download therefore
records each asset's SHA-256 for review and, with --apksigner, checks that the
asset's single signer is GmsSignatureSpoofing.MICROG_CERT_SHA256.

--existing-prs decides whether a release already has its pull request: any PR
from this repository's deps/microg-<tag> branch, open, merged or closed, stops
the run, so a PR a maintainer closed is not reopened every week. A fork's PR from
a branch of the same name does not count.

Local use:
  python3 tools/ci/microg_release.py --check
  python3 tools/ci/microg_release.py --apply v0.3.20.252432
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import urllib.request
from typing import NamedTuple

ROOT = Path(__file__).resolve().parents[2]
API = 'https://api.github.com/repos/microg/GmsCore/releases/latest'
DOWNLOAD = 'https://github.com/microg/GmsCore/releases/download/'
ISS = 'tools/package/gesher.iss'
HELPER = 'tools/package/gesher-app-microg.ps1'
CATALOG = 'tools/i18n/messages.json'
GENERATED = ('app/java/com/gesher/app/locale/UiMessages.java', 'compat/locale/ui_messages.h',
             'tools/package/ui-messages.iss', 'tools/package/ui-messages.json')
SPOOFING = 'app/java/com/gesher/server/GmsSignatureSpoofing.java'
MESSAGE_KEY = 'setup_microg_update'
# microG tags are v<major>.<minor>.<patch>.<Play services base>, without leading zeros.
NUMBER = r'(0|[1-9][0-9]{0,8})'
TAG = re.compile(rf'v{NUMBER}\.{NUMBER}\.{NUMBER}\.{NUMBER}')
GMS_ASSET = re.compile(r'com\.google\.android\.gms-[1-9][0-9]{0,11}\.apk')
VENDING_ASSET = re.compile(r'com\.android\.vending-[1-9][0-9]{0,11}\.apk')
SIGNER_LINE = re.compile(r'Signer #(\d+) certificate SHA-256 digest: ([0-9a-f]{64})')


class ReleaseError(RuntimeError):
    """The release, the repository's pins or an asset is not what a bump expects."""


class Pinned(NamedTuple):
    tag: str
    gms_asset: str
    vending_asset: str


class Release(NamedTuple):
    tag: str
    gms_asset: str
    vending_asset: str

    def url(self, asset: str) -> str:
        return f'{DOWNLOAD}{self.tag}/{asset}'


def parse_tag(tag: str) -> tuple[int, int, int, int]:
    """The numeric parts of a microG release tag; anything else is refused."""
    match = TAG.fullmatch(tag) if isinstance(tag, str) else None
    if not match:
        raise ReleaseError(f'Not a microG release tag (vMAJOR.MINOR.PATCH.BASE): {tag!r}')
    return tuple(int(part) for part in match.groups())  # type: ignore[return-value]


def display_version(tag: str) -> str:
    """The version the installer's update text names: 0.3.19 for v0.3.19.252432."""
    return '.'.join(str(part) for part in parse_tag(tag)[:3])


def is_newer(candidate: str, pinned: str) -> bool:
    return parse_tag(candidate) > parse_tag(pinned)


def read(root: Path, relative: str) -> str:
    return (root / relative).read_text(encoding='utf-8')


def write(root: Path, relative: str, text: str) -> None:
    (root / relative).write_text(text, encoding='utf-8', newline='\n')


def one(pattern: str, text: str, what: str) -> re.Match:
    matches = list(re.finditer(pattern, text, re.MULTILINE))
    if len(matches) != 1:
        raise ReleaseError(f'Expected one {what}, found {len(matches)}')
    return matches[0]


def pinned_release(root: Path = ROOT) -> Pinned:
    """The release Setup and the helper pin; they must agree with each other."""
    iss, helper = read(root, ISS), read(root, HELPER)
    tag = one(r'^#define MicrogRelease "([^"]*)"$', iss, f'MicrogRelease in {ISS}').group(1)
    parse_tag(tag)
    helper_tag = one(r"^\$microgRelease = '([^']*)'$", helper, f'$microgRelease in {HELPER}').group(1)
    if helper_tag != tag:
        raise ReleaseError(f'{ISS} pins {tag} but {HELPER} pins {helper_tag}')
    base = re.escape(DOWNLOAD + tag + '/')
    gms = one(base + f'({GMS_ASSET.pattern})', iss, f'GmsCore download in {ISS}').group(1)
    vending = one(base + f'({VENDING_ASSET.pattern})', iss, f'Companion download in {ISS}').group(1)
    helper_base = re.escape(DOWNLOAD + '$microgRelease/')
    for asset, what in ((gms, 'GmsCore'), (vending, 'Companion')):
        one(helper_base + re.escape(asset), helper, f'{what} download {asset} in {HELPER}')
    return Pinned(tag, gms, vending)


def release_from_api(data: dict) -> Release:
    """The tag and the two assets Setup downloads, from a GitHub release object."""
    if not isinstance(data, dict):
        raise ReleaseError('The release answer is not a JSON object')
    if data.get('draft') or data.get('prerelease'):
        raise ReleaseError(f'{data.get("tag_name")!r} is a draft or a prerelease')
    tag = data.get('tag_name')
    parse_tag(tag)
    found = {'GmsCore': [], 'Companion': []}
    for asset in data.get('assets') or ():
        name = asset.get('name', '') if isinstance(asset, dict) else ''
        kind = ('GmsCore' if GMS_ASSET.fullmatch(name) else
                'Companion' if VENDING_ASSET.fullmatch(name) else None)
        if kind:
            if asset.get('browser_download_url') != f'{DOWNLOAD}{tag}/{name}':
                raise ReleaseError(f'{name} is not served from {DOWNLOAD}{tag}/')
            found[kind].append(name)
    for kind, names in found.items():
        if len(names) != 1:
            raise ReleaseError(f'{tag} must publish exactly one {kind} APK, found {names}')
    return Release(tag, found['GmsCore'][0], found['Companion'][0])


def fetch_latest(token: str | None = None) -> dict:
    request = urllib.request.Request(API, headers={
        'Accept': 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28',
        'User-Agent': 'gesher-microg-release-check'})
    if token:
        request.add_header('Authorization', f'Bearer {token}')
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)


def load_release(path: str | None) -> Release:
    data = json.loads(Path(path).read_text(encoding='utf-8')) if path else \
        fetch_latest(os.environ.get('GH_TOKEN') or os.environ.get('GITHUB_TOKEN'))
    return release_from_api(data)


def replace_once(text: str, old: str, new: str, what: str) -> str:
    count = text.count(old)
    if count != 1:
        raise ReleaseError(f'Expected one {what} ({old}), found {count}')
    return text.replace(old, new)


def replace_message_version(text: str, pattern: str, old: str, new: str, where: str) -> str:
    """Replace the display version inside each of one message's entries, and nowhere else."""
    version = re.compile(r'(?<![0-9.])' + re.escape(old) + r'(?![0-9]|\.[0-9])')
    blocks = list(re.finditer(pattern, text, re.MULTILINE))
    if not blocks:
        raise ReleaseError(f'No {MESSAGE_KEY} in {where}')
    for block in reversed(blocks):
        body, count = version.subn(new, block.group(0))
        if count == 0:
            raise ReleaseError(f'{MESSAGE_KEY} in {where} does not name version {old}')
        text = text[:block.start()] + body + text[block.end():]
    return text


def edit_messages(root: Path, old: str, new: str) -> dict[str, str]:
    """The update text in the catalog and in the four files generated from it."""
    if old == new:
        return {}
    key = re.escape(MESSAGE_KEY)
    json_block = rf'^\s*"{key}": \{{[^{{}}]*\}}'
    patterns = {
        CATALOG: json_block,
        'tools/package/ui-messages.json': json_block,
        'tools/package/ui-messages.iss': rf'^[a-z]+\.{key}=.*$',
        'app/java/com/gesher/app/locale/UiMessages.java': rf'^.*case "{key}":.*$',
        'compat/locale/ui_messages.h': rf'^.*strcmp\(key, "{key}"\).*$',
    }
    return {relative: replace_message_version(read(root, relative), pattern, old, new, relative)
            for relative, pattern in patterns.items()}


def check_generated(root: Path) -> None:
    """The generated files must be what tools/i18n/generate.py makes of the catalog."""
    script = root / 'tools/i18n/generate.py'
    spec = importlib.util.spec_from_file_location('gesher_i18n_generate', script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.ROOT, module.CATALOG = root, root / CATALOG
    outputs = module.outputs()
    stale = [relative for relative in GENERATED if read(root, relative) != outputs[root / relative]]
    if stale:
        raise ReleaseError('Generated messages disagree with the catalog: ' + ', '.join(stale))


def apply(root: Path, release: Release) -> list[str]:
    """Move every pin to release. Returns the files changed; [] when already pinned."""
    parse_tag(release.tag)
    for asset, pattern in ((release.gms_asset, GMS_ASSET), (release.vending_asset, VENDING_ASSET)):
        if not pattern.fullmatch(asset):
            raise ReleaseError(f'Unexpected microG asset name: {asset!r}')
    pinned = pinned_release(root)
    if pinned == Pinned(*release):
        return []
    if not is_newer(release.tag, pinned.tag):
        raise ReleaseError(f'{release.tag} is not newer than the pinned {pinned.tag}')
    iss = read(root, ISS)
    iss = replace_once(iss, f'#define MicrogRelease "{pinned.tag}"',
                       f'#define MicrogRelease "{release.tag}"', f'MicrogRelease in {ISS}')
    for old, new, what in ((pinned.gms_asset, release.gms_asset, 'GmsCore'),
                           (pinned.vending_asset, release.vending_asset, 'Companion')):
        iss = replace_once(iss, f'{DOWNLOAD}{pinned.tag}/{old}', release.url(new), f'{what} URL in {ISS}')
    helper = read(root, HELPER)
    helper = replace_once(helper, f"$microgRelease = '{pinned.tag}'",
                          f"$microgRelease = '{release.tag}'", f'$microgRelease in {HELPER}')
    for old, new, what in ((pinned.gms_asset, release.gms_asset, 'GmsCore'),
                           (pinned.vending_asset, release.vending_asset, 'Companion')):
        helper = replace_once(helper, f'{DOWNLOAD}$microgRelease/{old}',
                              f'{DOWNLOAD}$microgRelease/{new}', f'{what} URL in {HELPER}')
    edits = {ISS: iss, HELPER: helper}
    edits.update(edit_messages(root, display_version(pinned.tag), display_version(release.tag)))
    originals = {relative: read(root, relative) for relative in edits}
    for relative, text in edits.items():
        write(root, relative, text)
    try:
        if pinned_release(root) != Pinned(*release):
            raise ReleaseError('The edited pins do not name the new release')
        check_generated(root)
    except Exception:
        for relative, text in originals.items():
            write(root, relative, text)
        raise
    return list(edits)


def official_signer(root: Path = ROOT) -> str:
    return one(r'MICROG_CERT_SHA256 =\s*"([0-9a-f]{64})";', read(root, SPOOFING),
               f'MICROG_CERT_SHA256 in {SPOOFING}').group(1)


def signer_digests(output: str) -> list[str]:
    """The certificate digests apksigner verify --print-certs reports, in order."""
    signers = [(int(number), digest) for number, digest in SIGNER_LINE.findall(output)]
    if [number for number, _ in signers] != list(range(1, len(signers) + 1)):
        raise ReleaseError('apksigner reported an unexpected signer list')
    return [digest for _, digest in signers]


def verify_signer(apksigner: str, apk: Path, expected: str) -> None:
    result = subprocess.run([apksigner, 'verify', '--print-certs', str(apk)],
                            capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise ReleaseError(f'apksigner rejected {apk.name}: {result.stderr.strip() or result.stdout.strip()}')
    digests = signer_digests(result.stdout)
    if digests != [expected]:
        raise ReleaseError(f'{apk.name} is signed by {digests}, not only the official microG signer {expected}')


def download(release: Release, directory: Path, apksigner: str | None, root: Path = ROOT) -> list[dict]:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    import pinned_download  # pylint: disable=import-outside-toplevel
    directory.mkdir(parents=True, exist_ok=True)
    expected = official_signer(root)
    assets = []
    for asset in (release.gms_asset, release.vending_asset):
        data = pinned_download.fetch([release.url(asset)], timeout=300, label=asset)
        path = directory / asset
        path.write_bytes(data)
        if apksigner:
            verify_signer(apksigner, path, expected)
        assets.append({'name': asset, 'url': release.url(asset), 'size': len(data),
                       'sha256': hashlib.sha256(data).hexdigest(),
                       'signer_sha256': expected if apksigner else None})
    return assets


def pr_body(pinned: Pinned, release: Release, assets: list[dict]) -> str:
    rows = '\n'.join(f'| `{a["name"]}` | {a["size"]:,} | `{a["sha256"]}` |' for a in assets)
    signer = ('`apksigner verify --print-certs` in this workflow reported a single signer for each '
              f'APK, the pinned official microG certificate `{assets[0]["signer_sha256"]}`.'
              if assets and all(a['signer_sha256'] for a in assets) else
              'This run did not check the signers with apksigner; the framework workflow and '
              'install-time checks verify them.')
    return f"""## Change and purpose

microG published [{release.tag}](https://github.com/microg/GmsCore/releases/tag/{release.tag}).
Setup and `gesher-app-microg.ps1 -AutoDownload` downloaded {pinned.tag}; this moves both
to {release.tag}, the same files a microG update changed in #937:

- `tools/package/gesher.iss`: `MicrogRelease` and the GmsCore and Companion URLs;
- `tools/package/gesher-app-microg.ps1`: `$microgRelease` and the two asset names;
- the installer's update text (`setup_microg_update`, now {display_version(release.tag)}) in
  `tools/i18n/messages.json` and the files `tools/i18n/generate.py` makes from it.

GsfProxy stays at v0.1.0. Profiles that recorded {pinned.tag} are offered the update by Setup.
Read microG's release notes before approving: a release can change behavior Gesher relies on.

## Android contract and project scope

No runtime code changes: the same official, unmodified microG APKs are downloaded from a newer
release and verified by the existing signer checks. Within project scope.

## Validation

| Asset | Bytes | SHA-256 |
| --- | ---: | --- |
{rows}

{signer} No hash is pinned in the repository: the framework workflow's
"Setup's microG release assets carry the pinned microG signer" step downloads these URLs from
`gesher.iss` and runs them through the production addon gates. Unverified here: a Windows
install and microG sign-in with this release.

Opened by `.github/workflows/microg-release-check.yml` (`tools/ci/microg_release.py`). It needs
the usual review before any merge label.

## Contributor checklist

Not applicable: this is an automated pin update. The reviewer inspects the diff and microG's
release notes before any merge label.
"""


def commit_message(pinned: Pinned, release: Release, assets: list[dict]) -> str:
    lines = [f'deps(microg): move the bundled microG to {release.tag}', '',
             f'Setup and gesher-app-microg.ps1 -AutoDownload now fetch microG {release.tag}',
             f'(GmsCore {release.gms_asset} and Companion {release.vending_asset})',
             f'instead of {pinned.tag}. The installer\'s update text names',
             f'{display_version(release.tag)}.']
    if assets:
        lines += ['', 'SHA-256 of the release assets:'] + [f'  {a["name"]}: {a["sha256"]}' for a in assets]
    return '\n'.join(lines) + '\n'


def existing_prs(prs: object) -> list[str]:
    """This repository's PRs for a release branch, in any state, from `gh pr list --json
    number,state,isCrossRepository`. A fork's PR from a branch of the same name is ignored."""
    if not isinstance(prs, list):
        raise ReleaseError('The pull request list is not a JSON array')
    found = []
    for pr in prs:
        if not (isinstance(pr, dict) and isinstance(pr.get('number'), int)
                and isinstance(pr.get('state'), str) and isinstance(pr.get('isCrossRepository'), bool)):
            raise ReleaseError(f'Unexpected pull request entry: {pr!r}')
        if not pr['isCrossRepository']:
            found.append(f'#{pr["number"]} {pr["state"]}')
    return found


def github_output(values: dict) -> None:
    path = os.environ.get('GITHUB_OUTPUT')
    if path:
        with open(path, 'a', encoding='utf-8') as out:
            for key, value in values.items():
                out.write(f'{key}={value}\n')


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--check', action='store_true', help='print the latest release and whether it is newer')
    mode.add_argument('--apply', metavar='TAG', help='move the pins to this release (the latest one)')
    mode.add_argument('--existing-prs', type=Path, metavar='JSON',
                      help='skip when this `gh pr list` answer holds a same-repository PR in any state')
    parser.add_argument('--branch', default='the release branch', help='with --existing-prs: named in the notice')
    parser.add_argument('--root', type=Path, default=ROOT, help=argparse.SUPPRESS)
    parser.add_argument('--release-json', help='a saved releases/latest answer instead of the API')
    parser.add_argument('--download', type=Path, metavar='DIR', help='with --apply: fetch and hash the APKs')
    parser.add_argument('--apksigner', help='with --download: verify each APK\'s signer with this apksigner')
    parser.add_argument('--pr-body', type=Path, help='with --apply: write the pull request body here')
    parser.add_argument('--commit-message', type=Path, help='with --apply: write the commit message here')
    args = parser.parse_args(argv)
    root = args.root.resolve()
    try:
        if args.existing_prs:
            found = existing_prs(json.loads(args.existing_prs.read_text(encoding='utf-8')))
            if found:
                print(f'::notice::{args.branch} already has {", ".join(found)}; nothing to do')
            github_output({'skip': str(bool(found)).lower()})
            return 0
        pinned = pinned_release(root)
        if args.check:
            release = load_release(args.release_json)
            newer = is_newer(release.tag, pinned.tag)
            print(f'latest {release.tag}, pinned {pinned.tag}: {"newer" if newer else "not newer"}')
            github_output({'latest': release.tag, 'pinned': pinned.tag, 'newer': str(newer).lower()})
            return 0
        parse_tag(args.apply)
        release = load_release(args.release_json)
        if release.tag != args.apply:
            raise ReleaseError(f'The latest release is {release.tag}, not {args.apply}')
        changed = apply(root, release)
        if not changed:
            print(f'{release.tag} is already pinned; nothing to change')
            github_output({'changed': 'false'})
            return 0
        assets = download(release, args.download, args.apksigner, root) if args.download else []
        if args.pr_body:
            args.pr_body.write_text(pr_body(pinned, release, assets), encoding='utf-8')
        if args.commit_message:
            args.commit_message.write_text(commit_message(pinned, release, assets), encoding='utf-8')
        print(f'{pinned.tag} -> {release.tag}: ' + ', '.join(changed))
        github_output({'changed': 'true'})
        return 0
    except (ReleaseError, OSError, ValueError) as error:
        print(f'error: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
