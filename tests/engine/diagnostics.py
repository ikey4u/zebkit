"""Check diagnostic modules in real renderer and browser processes."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import check, finish, skip  # noqa: E402


with tempfile.TemporaryDirectory(prefix='plugin tests ') as tmp:
    root = Path(tmp)
    native = Path(__file__).resolve().parents[2] / 'examples/hooks/native'
    page = root / 'page.html'
    page.write_text("""<iframe srcdoc="ready"></iframe><script>
      const worker = new Worker(URL.createObjectURL(new Blob(['postMessage(1); close()'])));
      window.ready = new Promise(resolve => worker.onmessage = () => setTimeout(resolve, 250));
    </script>""")
    stop = root / 'stop.mjs'
    stop.write_text("""export default view => view.on('load', async event => {
        if (event === 'finished') {
            await view.evaluate('window.ready');
            zebkit.quit();
        }
    });""")

    def invoke(*args, logging=True):
        output = root / 'events.jsonl'
        output.unlink(missing_ok=True)
        command = [sys.argv[1], '--headless', '--no-sandbox', '--user-data-dir=' + tmp,
                   '--hook', str(stop), *args]
        if logging:
            command += ['--hook-log', str(output)]
        proc = subprocess.run([*command, page.as_uri()], capture_output=True, timeout=25)
        records = [json.loads(row) for row in output.read_bytes().splitlines()] if output.exists() else []
        return proc, records

    def module(name, source, workers=False):
        (root / (name + '.mjs')).write_text(source)
        manifest = root / (name + '.json')
        manifest.write_text(json.dumps({'name': name, 'renderer': {
            'script': name + '.mjs', 'includeWorkers': workers}}))
        return '--hook=' + str(manifest)

    # (module (func (export "add") (param i32) (result i32) local.get 0 i32.const 1 i32.add))
    wasm = bytes.fromhex('0061736d01000000 01060160017f017f 03020100 070701036164640000 0a09010700200041016a0b')
    metrics = module('metrics', 'const bytes = new Uint8Array(' + str(list(wasm)) + ');' + """
        const {add} = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
        export function onContext(name, id) {
            if (typeof document !== 'undefined' || typeof zebkit !== 'undefined' ||
                typeof window !== 'undefined' || globalThis.shared) return -1;
            return add(id);
        }
    """, True)
    frames = module('frames', 'globalThis.shared = true; export function onContext(){return 10;}')
    broken = module('broken', 'export function onContext(){throw Error("broken");}')
    invalid = module('invalid', 'export default 3;')
    proc, events = invoke(frames, metrics, broken, invalid)
    check(proc.returncode == 0, 'renderer diagnostics exit normally', proc.stderr[-500:] if proc.returncode else None)
    check(any(e['topic'] == 'renderer.configured' and e['payload'] == {'loaded': 3, 'failed': 1}
              for e in events), 'configuration reports registration failures separately')
    samples = [e for e in events if e['topic'] == 'observer.sample']
    values = [e['payload'] for e in samples if e['plugin'] == 'metrics']
    check({'frame.created', 'subframe.created', 'worker.created', 'worker.released'} <=
          {e['event'] for e in values}, 'WASM observes frame and worker metadata', values)
    check(values and all(e['value'] == 1 + e.get('worker_id', e.get('frame_id')) for e in values),
          'isolated module has no page, browser or peer globals')
    check(any(e['plugin'] == 'frames' for e in samples) and
          not any(e['plugin'] == 'frames' and e['process'] == 'worker' for e in samples),
          'frame-only subscription')
    errors = [(e['plugin'], e['pid']) for e in events if e['topic'] == 'observer.error']
    check({name for name, pid in errors} == {'broken', 'invalid'} and len(errors) == len(set(errors)),
          'failed modules disabled once per renderer')
    details = {e['plugin']: e['payload']['error'] for e in events if e['topic'] == 'observer.error'}
    check('broken' in details['broken'] and 'onContext' in details['invalid'],
          'runtime and export failures include an explanation', details)
    spin = module('spin', 'export function onContext() { for (;;) {} }')
    startup = module('startup', 'while (true) {}')
    syntax = module('syntax', 'export function bad( {')
    rejected = module('rejected', 'throw Error("bad init"); export function onContext(){}')
    proc, events = invoke(spin, startup, syntax, rejected, metrics)
    errors = {e['plugin']: e['payload']['error'] for e in events if e['topic'] == 'observer.error'}
    check(proc.returncode == 0 and 'timed out' in errors.get('spin', '') and
          'timed out' in errors.get('startup', ''), 'module and callback timeouts', errors)
    check('SyntaxError' in errors.get('syntax', '') and
          any(e['topic'] == 'observer.sample' and e['plugin'] == 'metrics' for e in events),
          'syntax failure and termination do not disable unrelated modules')
    check('bad init' in errors.get('rejected', ''), 'module evaluation reports the original error')
    # Retain ordinary V8 heap objects. ArrayBuffers use external storage.
    large = module('large', """
        const held = [];
        for (let i = 0; i < 96; ++i) held.push(new Array(256 * 1024).fill(i));
        export function onContext() { return held.length; }
    """)
    proc, events = invoke(large)
    check(proc.returncode == 0 and any(e['topic'] == 'observer.error' and
          'heap limit exceeded' in e['payload']['error'] for e in events),
          'heap exhaustion disables diagnostics without losing the renderer')
    proc, _ = invoke(metrics, logging=False)
    check(proc.returncode > 0 and b'require --hook-log' in proc.stderr, 'reject missing diagnostic sink')
    proc, _ = invoke('--hook-native=relative.so')
    check(proc.returncode > 0, 'reject relative native paths')

    if sys.platform == 'linux' and platform.machine() == 'x86_64':
        missing = [c for c in ('cc', 'g++', 'rustc') if not shutil.which(c)]
        if missing:
            skip('native diagnostic libraries', 'missing ' + ', '.join(missing))
            sys.exit(finish())
        libraries = []
        for source, compiler in [('diagnostics.c', 'cc'), ('diagnostics.c', 'g++'), ('example.c', 'cc')]:
            output = root / (compiler + source + '.so')
            subprocess.run([compiler, '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                            str(native / source), '-o', str(output)], check=True)
            libraries.append('--hook-native=' + str(output))
        c, cpp, incompatible = libraries
        for plugin in [c, cpp]:
            proc, events = invoke(plugin)
            messages = [e['payload'] for e in events if e['topic'] == 'native.event']
            check(proc.returncode == 0 and {'view.created', 'frame.created', 'worker.created'} <= set(messages)
                  and sum(e['topic'] == 'native.stop' for e in events) == 1,
                  'native lifecycle ' + Path(plugin).name, proc.stderr[-500:] if proc.returncode else None)
        rust = root / 'rust.so'
        subprocess.run(['rustc', '--edition=2021', '--crate-type', 'cdylib', str(native / 'rust.rs'),
                        '-o', str(rust)], check=True)
        proc, events = invoke(c, '--hook-native', str(rust))
        check(proc.returncode == 0 and [(e['plugin'], e['payload']) for e in events
              if e['topic'] in ('demo', 'native.stop')] == [('demo.rust', 'stop'), ('contexts', 'stopped')],
              'Rust and C instances stop in reverse order')
        short = root / 'short.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-I', str(native), '-x', 'c', '-', '-o', str(short)],
                       input=b"""
            #include "zebkit/plugin.h"
            const zkp_plugin_v1 *zebkit_plugin_query_v1(void) {
                static const zkp_header h = ZKP_V1(zkp_header, ZKP_PLUGIN);
                return (const zkp_plugin_v1 *)&h;
            }
        """, check=True)
        proc, events = invoke('--hook-native=' + str(short))
        check(proc.returncode > 0 and b'incompatible native plugin' in proc.stderr and not events,
              'short ABI table refused before start')
        probe = root / 'probe.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-I', str(native), '-x', 'c', '-', '-o', str(probe)],
                       input=b"""
            #include <stdio.h>
            #include <stdlib.h>
            #include "zebkit/plugin.h"
            __attribute__((constructor)) static void marker(void) {
                const char *name = getenv("ZEBKIT_TEST_CONSTRUCTOR");
                FILE *file = name ? fopen(name, "wb") : NULL;
                if (file) fclose(file);
            }
            static zkp_status event(void *state, zkp_bytes name, int pid, int id, int version) {
                return ZKP_LIMIT;
            }
            static zkp_status start(const zkp_host_v1 *host, zkp_bytes config, void **out) {
                const zkp_diagnostics_v1 *api;
                const void *unused;
                zkp_bytes topic = ZKP_LITERAL("empty");
                if (host->query(NULL, 6, 1, 0, &unused) != ZKP_INVALID ||
                    host->log(NULL, topic, zkp_slice(NULL, 0)) != ZKP_INVALID ||
                    host->log(host->context, topic, zkp_slice(NULL, 1)) != ZKP_INVALID ||
                    host->log(host->context, topic, zkp_slice(NULL, 0)) != ZKP_OK ||
                    zkp_get_diagnostics(host, &api) != ZKP_OK ||
                    api->subscribe(NULL, event) != ZKP_INVALID) return ZKP_FAILED;
                return api->subscribe(host->context, event);
            }
            static void stop(void *instance) {}
            const zkp_plugin_v1 *zebkit_plugin_query_v1(void) {
                static const zkp_plugin_v1 p = {ZKP_V1(zkp_plugin_v1, ZKP_PLUGIN),
                    {"probe",5},0,0,start,stop};
                return &p;
            }
        """, check=True)
        marker = root / 'loaded'
        refused = subprocess.run([sys.argv[1], '--hook-native', str(probe), '--hook-log', str(root)],
                                 env={**os.environ, 'ZEBKIT_TEST_CONSTRUCTOR': str(marker)},
                                 capture_output=True, timeout=5)
        check(refused.returncode > 0 and b'cannot open' in refused.stderr and not marker.exists(),
              'failed log validation precedes native constructors')
        proc, events = invoke('--hook-native=' + str(probe))
        check(proc.returncode == 0 and any(e['topic'] == 'empty' and e['payload'] == '' for e in events),
              'NULL context rejected, empty slice accepted')
        check([e['payload'] for e in events if e['topic'] == 'plugin.error'] ==
              [{'status': -6, 'event': 'view.created'}], 'failed callback disabled with status')
        proc, events = invoke(c, cpp)
        check(proc.returncode > 0 and b'duplicate native plugin' in proc.stderr and not events,
              'duplicate IDs rejected before start')
        proc, events = invoke(c, incompatible)
        check(proc.returncode > 0 and b'native start failed' in proc.stderr and
              [e['topic'] for e in events] == ['native.stop'], 'start failure rolls back the first instance',
              [e['topic'] for e in events])
sys.exit(finish())
