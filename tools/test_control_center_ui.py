#!/usr/bin/env python3
"""Static checks of the Control Center's WPF resources and texts.

Runs without Windows. Every window view is composed the way the view loader
composes it (the shared theme, then each page include in place); within that
whole document every StaticResource/DynamicResource key must be defined by the
theme or the view, or be one the controller supplies at load time. Every text
key the views and the panel scripts use must exist in English and Hebrew in the
source catalog tools/i18n/messages.json (ui-messages.json is generated from
it), and Setup (gesher.iss) must install every view, page and dot-sourced
panel script. Setup's Aurora Store task must read Aurora's installed record
where the device writes it and the Control Center's Store page reads it
(issue 892).
WPF loading itself is exercised on Windows by the Android*Checks and
ControlPanel*Checks scripts.

    python3 tools/test_control_center_ui.py [--root DIR]
"""
import argparse
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

WPF = '{http://schemas.microsoft.com/winfx/2006/xaml/presentation}'
XAML = '{http://schemas.microsoft.com/winfx/2006/xaml}'
INCLUDE = '{urn:gesher:panel-view}Include'
THEME_FILE = 'gesher-panel-theme.xaml'
REFERENCE = re.compile(r'\{(StaticResource|DynamicResource) ([A-Za-z0-9_.]+)\}')
TEXT_RESOURCE = re.compile(r'\{DynamicResource Text_([A-Za-z0-9_]+)\}')
# Text keys named as string literals in the panel scripts: Get-GesherText
# arguments, route labels, status keys and lookup tables.
TEXT_LITERAL = re.compile(r"""['"]((?:cp|android)_[a-z0-9_]+)['"]""")
PANEL_SCRIPTS = ('gesher-control-panel.ps1', 'gesher-android-*.ps1', 'gesher-panel-*.ps1')
DOT_SOURCE = re.compile(r"""^\s*\.\s*\(Join-Path \$(?:here|PSScriptRoot) '([^']+)'\)""", re.M)


class Checks:
    def __init__(self):
        self.failures = []
        self.count = 0

    def expect(self, condition, message):
        self.count += 1
        if not condition:
            self.failures.append(message)


def keys_of(root):
    return {element.get(XAML + 'Key') for element in root.iter() if element.get(XAML + 'Key')}


def runtime_resources(scripts):
    """Keys the controller supplies: New-PanelView 'view' @{ Key = ... } or $view.Resources['Key'] = ..."""
    keys = set()
    for source in scripts.values():
        for table in re.findall(r"New-PanelView\s+'[a-z]+'\s+@\{(.*?)\}\s*$", source, re.M):
            keys.update(re.findall(r'([A-Za-z]+)\s*=', table))
        keys.update(re.findall(r"\.Resources\['([A-Za-z]+)'\]\s*=", source))
    return keys


def compose(package, path, checks):
    """The view as the loader builds it: page includes replaced by their pages."""
    root = ET.parse(path).getroot()
    pending = [root]
    while pending:
        parent = pending.pop()
        for index, child in enumerate(list(parent)):
            if child.tag == INCLUDE:
                page_file = package / f"gesher-panel-page-{child.get('Page')}.xaml"
                checks.expect(page_file.is_file(), f'{path.name}: include of missing {page_file.name}')
                if page_file.is_file():
                    page = ET.parse(page_file).getroot()
                    parent.remove(child)
                    parent.insert(index, page)
                    pending.append(page)
            else:
                pending.append(child)
    return root


def check_views(package, scripts, checks):
    theme_path = package / THEME_FILE
    theme_keys = keys_of(ET.parse(theme_path).getroot()) if theme_path.is_file() else set()
    supplied = runtime_resources(scripts)
    texts = set()
    views = [p for p in sorted(package.glob('gesher-panel-*.xaml'))
             if p.name != THEME_FILE and not p.name.startswith('gesher-panel-page-')]
    checks.expect(len(views) >= 4, f'expected the dashboard, confirm, message and appinfo views, found {len(views)}')
    for path in views:
        root = compose(package, path, checks)
        checks.expect(root.tag == WPF + 'Window', f'{path.name}: the root element is not a Window')
        own = keys_of(root)
        for element in root.iter():
            for value in element.attrib.values():
                for kind, key in REFERENCE.findall(value):
                    if key.startswith('Text_'):
                        texts.add(key[len('Text_'):])
                        continue
                    defined = key in own or key in theme_keys or (kind == 'DynamicResource' and key in supplied)
                    checks.expect(defined, f'{path.name}: {kind} {key} is not defined by the theme or the view')
    for path in [theme_path] + sorted(package.glob('gesher-panel-page-*.xaml')):
        if path.is_file():
            texts.update(TEXT_RESOURCE.findall(path.read_text(encoding='utf-8')))
    return texts


def check_texts(catalog_path, scripts, texts, checks):
    catalog = json.loads(catalog_path.read_text(encoding='utf-8'))['messages']
    used = {key: 'XAML' for key in texts}
    for name, source in scripts.items():
        for key in TEXT_LITERAL.findall(source):
            used.setdefault(key, name)
    for key, user in sorted(used.items()):
        entry = catalog.get(key)
        checks.expect(entry is not None, f'{key} ({user}): missing from tools/i18n/messages.json')
        if entry is not None:
            for language in ('en', 'he'):
                checks.expect(bool(entry.get(language)), f'{key} ({user}): no {language} text')
    return len(used)


def check_setup(package, scripts, checks):
    """Setup installs each Control Center file next to gesher-control-panel.ps1."""
    setup = (package / 'gesher.iss').read_text(encoding='utf-8-sig')
    required = {path.name for path in package.glob('gesher-panel-*.xaml')}
    for source in scripts.values():
        required.update(DOT_SOURCE.findall(source))
    for name in sorted(required):
        entry = f'Source: "{name}"; DestDir: "{{app}}"; Flags: ignoreversion'
        checks.expect(entry in setup, f'gesher.iss does not install {name}')


def check_store_task(root, package, scripts, checks):
    """Setup hides its Aurora Store task only for the record the Store page reads."""
    setup = (package / 'gesher.iss').read_text(encoding='utf-8-sig')
    task = re.search(r'^Name: "aurora";.*$', setup, re.M)
    checks.expect(task is not None, 'gesher.iss has no aurora task')
    if task:
        checks.expect('Flags: unchecked' in task.group(0), 'the aurora task is no longer offered unchecked')
        checks.expect('Check: not AuroraInstalled' in task.group(0), 'the aurora task is offered even when Aurora Store is installed')
    detect = re.search(r'^function AuroraInstalled\(\): Boolean;.*?^end;', setup, re.M | re.S)
    checks.expect(detect is not None, 'gesher.iss has no AuroraInstalled')
    body = detect.group(0) if detect else ''
    record = "StoreProfile() + '\\public-shell\\com.aurora.store\\metadata.properties'"
    checks.expect(record in body, "AuroraInstalled does not read the profile's public-shell record of com.aurora.store")
    for line in ('format=Gesher public shell v1', 'package=com.aurora.store'):
        checks.expect(f"'{line}'" in body, f'AuroraInstalled does not require the line {line}')
    checks.expect('Result := HasFormat and HasPackage;' in body, 'AuroraInstalled does not require the complete record')
    profile = re.search(r'^function StoreProfile\(\): String;.*?^end;', setup, re.M | re.S)
    profile = profile.group(0) if profile else ''
    checks.expect("GetEnv('GESHER_PROFILE')" in profile and "'{localappdata}\\Gesher'" in profile,
                  'StoreProfile does not name the profile gesher-app-microg.ps1 installs into')
    runtime = (package / 'gesher-runtime-files.ps1').read_text(encoding='utf-8-sig')
    checks.expect("if ($env:GESHER_PROFILE) { return [IO.Path]::GetFullPath($env:GESHER_PROFILE) }" in runtime
                  and "(Join-Path $appData 'Gesher')" in runtime,
                  'Get-GesherProfileRoot no longer matches StoreProfile in gesher.iss')
    # The store helper is started, and Aurora downloaded, only for the selected task.
    checks.expect("if WizardIsTaskSelected('aurora') and not AuroraSkipped then" in setup,
                  'Setup passes -InstallStore without the aurora task')
    # The device's side of the record.
    app_shell = (root / 'app/java/com/gesher/app/shell/AppShell.java').read_text(encoding='utf-8')
    checks.expect('"Gesher public shell v1".equals(metadata.getProperty("format"))' in app_shell
                  and 'List.of("format", "package",' in app_shell
                  and 'new File(dir, "metadata.properties")' in app_shell,
                  'AppShell.registerPublic no longer writes the format and package lines AuroraInstalled reads')
    public_shell = (root / 'app/java/com/gesher/app/shell/PublicAppShell.java').read_text(encoding='utf-8')
    checks.expect('"metadata.properties"' in public_shell,
                  'PublicAppShell remove no longer deletes metadata.properties with the package')
    # The Control Center's side: the same folder, file and package.
    panel = scripts.get('gesher-control-panel.ps1', '')
    checks.expect("$script:PublicShellRoot = Join-Path $root 'public-shell'" in panel,
                  'the Control Center no longer lists apps from <profile>\\public-shell')
    apps = scripts.get('gesher-panel-apps.ps1', '')
    checks.expect("Join-Path $directory.FullName 'metadata.properties'" in apps,
                  'the Control Center no longer reads metadata.properties')
    refresh = scripts.get('gesher-panel-refresh.ps1', '')
    checks.expect("$_.Package -eq 'com.aurora.store'" in refresh,
                  "the Store page no longer recognizes com.aurora.store")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    package = args.root / 'tools/package'
    scripts = {}
    for pattern in PANEL_SCRIPTS:
        for path in sorted(package.glob(pattern)):
            scripts[path.name] = path.read_text(encoding='utf-8-sig')
    checks = Checks()
    texts = check_views(package, scripts, checks)
    used = check_texts(args.root / 'tools/i18n/messages.json', scripts, texts, checks)
    check_setup(package, scripts, checks)
    check_store_task(args.root, package, scripts, checks)
    for message in checks.failures:
        print('FAIL:', message)
    if checks.failures:
        return 1
    print(f'PASS: Control Center UI resources and texts ({checks.count} checks, {used} text keys)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
