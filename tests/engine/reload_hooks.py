"""Reload browser plugins in an embedded engine without replacing host observers."""
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import check, finish, must_wait, zebkit  # noqa: E402


def rejected(reason):
    try:
        zebkit.reload_hooks()
    except zebkit.Error as e:
        check(reason in str(e), 'registration rejected: ' + reason, str(e))
    else:
        check(False, 'registration unexpectedly succeeded')


with tempfile.TemporaryDirectory(prefix='embed hooks ') as tmp:
    root = Path(tmp)
    plugin = root / 'plugin.mjs'
    dependency = root / 'value.mjs'
    second = root / 'second.mjs'
    wasm = root / 'handler.wasm'
    log = root / 'output.jsonl'
    dependency.write_text('export const value = 1;')
    module = root / 'metrics.mjs'
    module.write_text("export function onContext() { return 11; }")
    manifest = root / 'hook.json'
    manifest.write_text(json.dumps({'name': 'test', 'browser': plugin.name,
                                    'renderer': {'script': module.name}}))
    second.write_text("export default {onViewCreated(view) { zebkit.log('next'); }};")
    wasm.write_bytes(bytes.fromhex('0061736d01000000 010401600000 03020100 07080104696e69740000 0a040102000b'))
    preload = root / 'preload.js'
    preload.write_text('globalThis.preloaded = 1')
    plugin.write_text("""import {value} from './value.mjs';
        export default {
          onViewCreated(view) {
            zebkit.log('version', {value});
            view.on('load', event => zebkit.log('plugin.load', event));
            view.on('console', e => zebkit.log('plugin.console', [e.message, e.dropped]));
          },
          dispose() { zebkit.log('disposed', value); }
        };""")
    argv = [sys.argv[0], '--zebkit-run-preload=' + str(preload), '--no-sandbox', '--headless', '--user-data-dir=' + tmp,
            '--zebkit-run-hook=' + str(manifest), '--zebkit-run-hook=' + str(second),
            '--zebkit-run-hook=' + str(wasm), '--zebkit-run-hook-log=' + str(log)]
    assert zebkit.init(argv) == 0
    try:
        created = []
        zebkit.on_view_created(created.append)
        views = [zebkit.View()]
        loaded = []
        views[0].on_load(lambda event, url: loaded.append(url) if event == zebkit.LOAD_FINISHED else None)
        console = []
        views[0].on_console(console.append)
        views[0].load('data:text/html,<body><iframe srcdoc="first"></iframe></body>')
        must_wait(lambda: loaded, 'original document')

        def subframes():
            # The writer may be partway through a batch.
            lines = log.read_bytes().split(b'\n')[:-1]
            return [json.loads(row) for row in lines if b'"subframe.created"' in row and b'"observer.sample"' in row]

        must_wait(subframes, 'initial renderer subscription')
        original = subframes()[0]
        check(original['config_version'] == 1 and original['payload']['value'] == 11, 'first renderer snapshot')

        views[0].evaluate("console.log('both'); true", lambda result, error: None)
        must_wait(lambda: console, 'host received console')
        replacement = []
        views[0].on_console(replacement.append)
        views[0].evaluate("console.log('replacement'); true")
        must_wait(lambda: replacement, 'new console callback')
        views[0].on_console(None)
        finished = []
        views[0].evaluate("console.log('plugin only'); true", lambda *args: finished.append(True))
        must_wait(lambda: finished, 'plugin-only event')
        views[0].on_console(console.append)
        views[0].evaluate("console.log('restored'); true")
        must_wait(lambda: len(console) >= 2, 'restored callback')
        check([e['message'] for e in console] == ['both', 'restored'] and
              [e['message'] for e in replacement] == ['replacement'],
              'host console replacement and removal affect only the current listener')
        module.write_text("export function onContext() { return 22; }")
        preload.write_text('globalThis.preloaded = 2')
        dependency.write_text('export const value = 2;')
        manifest.write_text(json.dumps({'name': 'replaced', 'browser': plugin.name,
                                        'renderer': {'script': module.name}}))
        queued = []
        def change_version(result, error):
            zebkit.post(lambda: queued.append('pumped'))
            check(zebkit.reload_hooks() == 2, 'successful registration advances the version')
            check(not queued, 'synchronous reload and imports do not pump queued callbacks')
            queued.append('reloaded')

        views[0].evaluate("document.body.appendChild(document.createElement('iframe')); true", change_version)
        must_wait(lambda: 'pumped' in queued, 'posted callback after reload')
        must_wait(lambda: len(subframes()) >= 2, 'last frame of previous generation')
        old = subframes()[1]
        check(old['plugin'] == 'test' and old['config_version'] == 1 and old['payload']['value'] == 11,
              'previous renderer batch retains its observer and value')
        manifest.write_text(json.dumps({'name': 'test', 'browser': plugin.name,
                                        'renderer': {'script': module.name}}))
        views[0].evaluate("document.body.appendChild(document.createElement('iframe')); true",
                          lambda result, error: check(result is True and not error, 'append an iframe'))
        must_wait(lambda: len(subframes()) > 2, 'post-reload subframe')
        current = subframes()[-1]
        check(current['pid'] == original['pid'] and current['config_version'] == 2
              and current['plugin'] == 'replaced' and current['payload']['value'] == 22,
              'already running renderer uses the new version')
        views.append(zebkit.View())
        values = []
        views[-1].on_load(lambda e, url: views[-1].evaluate('globalThis.preloaded', lambda v, err: values.append(v))
                          if e == zebkit.LOAD_FINISHED else None)
        views[-1].load('data:text/html,version')
        must_wait(lambda: values, 'new preload')
        check(values == [2], 'successful reload includes preloads')
        module.write_text("export function onContext() { return 33; }")
        dependency.write_text('export const value = 3;')
        second.write_text("throw new Error('bad registration');")
        rejected('bad registration')
        views.append(zebkit.View())
        second.write_text("export default () => zebkit.log('next');")
        wasm.write_bytes(b'broken')
        rejected('WebAssembly')
        views.append(zebkit.View())
        wasm.unlink()
        rejected('cannot read')
        before = len(subframes())
        views[0].evaluate("document.body.appendChild(document.createElement('iframe')); true",
                          lambda result, error: None)
        must_wait(lambda: len(subframes()) > before, 'subframe after rejected reload')
        check(subframes()[-1]['payload']['value'] == 22, 'rejected module is never published')
        wasm.write_bytes(bytes.fromhex('0061736d01000000 010401600000 03020100 07080104696e69740000 0a040102000b'))
        manifest.write_text(json.dumps({'name': 'test', 'browser': plugin.name}))
        check(zebkit.reload_hooks() == 3, 'renderer observers can be removed without restarting')

        def events_for_version():
            return [event for row in log.read_bytes().split(b'\n')[:-1]
                    if (event := json.loads(row))['config_version'] == 3 and event['pid'] == original['pid']]

        must_wait(lambda: any(e['topic'] == 'renderer.configured' and e['payload'] == {'loaded': 0, 'failed': 0}
                              for e in events_for_version()), 'renderer confirmed observer removal')
        views[0].evaluate("document.body.appendChild(document.createElement('iframe')); true",
                          lambda result, error: None)
        must_wait(lambda: any(e['topic'] == 'subframe.created' for e in events_for_version()),
                  'remaining frame diagnostics')
        check(not any(e['topic'] == 'observer.sample' for e in events_for_version()),
              'removed module no longer receives events')
        check(views == created, 'the embedded host and browser plugins both see all views')
        zebkit.on_view_created(None)
    finally:
        check(zebkit.shutdown(), 'embedded shutdown')
    events = [json.loads(line) for line in log.read_bytes().splitlines()]
    check([(e['config_version'], e['payload']['value']) for e in events if e['topic'] == 'version']
          == [(1, 1), (2, 2), (2, 2), (2, 2)], 'failed batches preserve old closures and version')
    check(any(e['topic'] == 'plugin.load' and e['payload'] == 'finished' for e in events),
          'plugin load coexists with host load')
    messages = [e['payload'] for e in events if e['topic'] == 'plugin.console']
    check(messages == [[name, 0] for name in ('both', 'replacement', 'plugin only', 'restored')],
          'plugin receives all console events across host callback changes', messages)
    check(any(e['topic'] == 'disposed' and e['payload'] == 1 for e in events), 'retired plugin disposed')
    check(sum(e['topic'] == 'next' for e in events) == 4, 'no duplicate or missing observers')
    check(sum(e['topic'] == 'session.reload' for e in events) == 2, 'only committed updates reported')
    check(sum(e['topic'] == 'disposed' and e['payload'] == 3 and e['plugin'] == 'test'
              for e in events) == 3, 'failed batches and shutdown release the correct plugin')
sys.exit(finish())
