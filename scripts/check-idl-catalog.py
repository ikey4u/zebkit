#!/usr/bin/env python3
"""Compare resolved IDL records with Blink's generated installation tables.

This is a source audit. It does not measure execution, hook interception or
feature exposure in any particular realm. Use --strict to require exact sets.
"""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re

TABLE = re.compile(
    r'IDLMemberInstaller::(?:NoAllocDirectCall)?(Attribute|Operation|ConstantValue)Config'
    r'\s+\w+\[\]\s*=\s*\{(.*?)\};', re.S)
ROW = re.compile(r'^\s*\{+\s*"([^"]+)",\s*([^,\n]+),\s*([^,\n]+),', re.M)
CONSTANT = re.compile(r'^\s*\{+\s*"([^"]+)",', re.M)
OWNER = re.compile(r'::InstallInterfaceTemplate,\s*[^,]+,\s*"([^"]+)"')
INSTALL = re.compile(r'IDLMemberInstaller::Install(?:Operations|Attributes)\([^;]*?"([^"]+)"', re.S)


INTERCEPTOR = re.compile(r'::(Named|Indexed)Property(Getter|Setter|Deleter)Callback,')
FACTORY = re.compile(r'CreateLegacyFactoryFunctionFunction\(\s*\w+,\s*(\w+)LegacyFactoryFunctionCallback,'
                     r'\s*"\1",\s*\d+,\s*V8(\w+)::GetWrapperTypeInfo')
INVOKE = re.compile(r'::(Invoke\w*)\(')
CALLBACK = re.compile(r'class_like_name = "(\w+)"')


def generated(root):
    names = set()
    special = defaultdict(set)
    callbacks = defaultdict(set)
    unclassified = []
    # An incremental build may still have sources left by other profiles.
    # Only inspect files named by the current toolchain's build edges.
    build = root.resolve().parents[4]
    prefix = str(root.resolve().relative_to(build).as_posix())
    source = re.compile(re.escape(prefix) + r'/[\w/]+/v8_\w+\.cc\b')
    files = set()
    with (build / 'toolchain.ninja').open(encoding='utf-8') as manifest:
        for line in manifest:
            if line.startswith('build ') and prefix in line:
                files.update(source.findall(line))
    for relative in sorted(files):
        path = build / relative
        text = path.read_text(encoding='utf-8')
        owner = OWNER.search(text) or INSTALL.search(text)
        if owner and '->SetCallHandler(' in text:
            special['constructor'].add(owner[1] + '.constructor')
        if owner and '->SetHandler(' in text:
            for part, verb in INTERCEPTOR.findall(text):
                action = {'Getter': 'Get', 'Setter': 'Set', 'Deleter': 'Delete'}[verb]
                special['interceptor'].add(f'{owner[1]}.[[{action}{part}]]')
        for name, interface in FACTORY.findall(text):
            special['factory'].add(f'{interface}.{name}')
        if '::Invoke' in text:
            for name in set(CALLBACK.findall(text)):
                callbacks[name].update(INVOKE.findall(text))
        if 'IDLMemberInstaller::' not in text:
            continue
        tables = list(TABLE.finditer(text))
        if not owner or not tables:
            unclassified.append(relative)
            continue
        for table in tables:
            kind, rows = table.groups()
            if kind == 'ConstantValue':
                entries = [(name, None, None) for name in CONSTANT.findall(rows)]
            else:
                entries = ROW.findall(rows)
            if len(entries) != len(rows.strip().splitlines()):
                unclassified.append(f'{relative}:{text.count(chr(10), 0, table.start())+1}')
            for name, getter, setter in entries:
                key = f'{owner[1]}.{name}'
                if kind == 'Attribute':
                    if getter.strip() != 'nullptr':
                        names.add(key + '#get')
                    if setter.strip() != 'nullptr':
                        names.add(key + '#set')
                else:
                    names.add(key)
    return names, unclassified, special, callbacks


def check_special(catalog, special, callbacks):
    # Blink's bind_gen/callback_function.py emits one class for all three.
    aliases = {'OnBeforeUnloadEventHandlerNonNull': 'EventHandlerNonNull',
               'OnErrorEventHandlerNonNull': 'EventHandlerNonNull'}
    report = {}
    for kind in ('constructor', 'factory', 'interceptor', 'callback'):
        targets = {entry['name'] for entry in catalog['members'] if entry['kind'] == kind}
        if kind == 'callback':
            paths = {}
            for target in sorted(targets):
                owner = target.partition('.')[0]
                impl = aliases.get(owner, owner)
                methods = sorted(callbacks[impl])
                paths[owner] = dict(implementation=impl, methods=methods)
                if 'Invoke' in methods:
                    special[kind].add(target)
            report['callbackPaths'] = paths
        # Generated interceptors also implement fallback setters, deleters
        # and indexed aliases. They need not have their own IDL declaration.
        report[kind] = dict(declared=len(targets), matched=len(targets & special[kind]),
                            missing=sorted(targets - special[kind]),
                            additional=sorted(special[kind] - targets))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('catalog', type=Path, help='JSON from zebkit-run --dump-idl-catalog')
    parser.add_argument('bindings', type=Path, help='gen/third_party/blink/renderer/bindings')
    parser.add_argument('--report', type=Path)
    parser.add_argument('--strict', action='store_true')
    args = parser.parse_args()
    catalog = json.loads(args.catalog.read_text())
    owners = {item['name']: item['kind'] for item in catalog['definitions']}
    expected = set()
    separate = Counter()
    for entry in catalog['members']:
        kind, name = entry['kind'], entry['name']
        owner = owners[name.partition('.')[0]]
        if owner == 'interface_mixins' or (owner == 'callback_interfaces' and kind != 'constant'):
            separate[owner] += 1
        elif kind in ('getter', 'setter', 'operation', 'constant', 'stringifier'):
            expected.add(name)
        else:
            separate[kind] += 1
    actual, unknown, special, callbacks = generated(args.bindings)
    extra = check_special(catalog, special, callbacks)
    if not actual or not expected:
        parser.error('no comparable records found')
    report = {'scope': 'Distinct installation table names and selected generated entry points. No runtime coverage.',
              'catalog': len(expected), 'generated': len(actual), 'matched': len(expected & actual),
              'outsideTables': dict(separate), 'entryPoints': extra, 'catalogOnly': sorted(expected - actual),
              'generatedOnly': sorted(actual - expected), 'unclassified': unknown}
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + '\n')
    print(f"{report['matched']} common names, {len(expected-actual)} catalog only, "
          f"{len(actual-expected)} generated only, {len(unknown)} unclassified tables/files")
    missing = sum(len(item.get('missing', [])) for item in extra.values())
    print(f'{missing} missing constructor, factory, interceptor or callback names')
    if args.strict and (expected != actual or unknown or missing):
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
