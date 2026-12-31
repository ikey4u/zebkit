"""Exercise the launcher and its embedded viewer against real browser processes."""
import http.client
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import Cdp, Engine, check, finish  # noqa: E402


def invoke(*args):
    return subprocess.run([*command, *args], capture_output=True, timeout=20,
                          env={**os.environ, 'ZEBKIT_ARGS': '--zebkit-run-hook=missing.mjs'})


def logging_wasm(size, memory=True):
    # on_view_created(i32 id) traps for id == 0, then calls the imported
    # log(0, 5, 5, size) over the bytes w.log"λ" in the first memory page.
    def section(number, payload):
        return bytes([number, len(payload)]) + payload

    code = bytes.fromhex('00 2000 45 0440 00 0b 4100 4105 4105 41') + size + bytes.fromhex('1000 0b')
    names = b'\x0fon_view_created\x00\x01'
    if memory:
        names += b'\x06memory\x02\x00'
    return (bytes.fromhex('0061736d01000000')
            + section(1, bytes.fromhex('02 60047f7f7f7f00 60017f00'))
            + section(2, b'\x01\x06zebkit\x03log\x00\x00')
            + section(3, b'\x01\x01')
            + section(5, b'\x01\x00\x01')
            + section(7, bytes([2 if memory else 1]) + names)
            + section(10, bytes([1, len(code)]) + code)
            + section(11, bytes.fromhex('010041000b09') + 'w.log"λ"'.encode()))


def viewer(*args, replay=False):
    path = root / 'viewer.stderr'
    with path.open('wb') as stderr, subprocess.Popen(
            [*command, '--hook-ui=no-open', *args], stderr=stderr) as proc:
        try:
            deadline = time.monotonic() + 15
            while True:
                match = re.search(rb'Hook Viewer: http://127\.0\.0\.1:(\d+)/#(\w+)', path.read_bytes())
                if match:
                    break
                if proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('viewer did not start')
                time.sleep(.05)
            port, token = match.groups()

            def get(route, **headers):
                conn = http.client.HTTPConnection('127.0.0.1', int(port), timeout=3)
                try:
                    conn.request('GET', route, headers=headers)
                    response = conn.getresponse()
                    return response.status, response.headers, response.read()
                finally:
                    conn.close()

            auth = {'Authorization': 'Bearer ' + token.decode()}
            status, headers, page = get('/')
            check(status == 200 and b'Hook Viewer' in page and token not in page
                  and headers['Cache-Control'] == 'no-store', 'embedded viewer and private link')
            route = '/events?offset=0'
            check(get(route)[0] == get(route, Origin='https://other.invalid', **auth)[0]
                  == get(route, Host='other.invalid', **auth)[0] == 403, 'viewer access controls')
            check(get('/events?file=/etc/hosts', **auth)[0] == 404, 'no server path selection')
            for _ in range(100):
                status, headers, body = get(route, **auth)
                if replay or b'view.created' in body:
                    break
                time.sleep(.03)
            check(status == 200 and token not in body, 'authorized event stream')
            if replay == 'overflow':
                check(headers['X-Missed-Events'] == '17' and body == b'{}\n' * 5000,
                      'bounded replay reports evictions')
            elif replay == 'long-line':
                warning = json.loads(body.splitlines()[0])
                check(warning['ts_us'] == 0 and warning['process'] == 'browser' and warning['skipped'] == 1,
                      'oversized line warning is visible in the viewer')
                check([json.loads(line).get('topic') for line in body.splitlines()] == ['log.oversize', 'last'],
                      'oversized records never swallow the following line')
            elif replay:
                check(body == b'bad line\n{"future":1}\n', 'replay preserves unfamiliar events')
            else:
                check(b'view.created' in body, 'live stream without an output file')
            cursor = headers['X-Next-Cursor']
            check(not get('/events?offset=' + cursor, **auth)[2], 'resume without duplicates')
        finally:
            proc.terminate()
            proc.wait(timeout=5)


with tempfile.TemporaryDirectory(prefix='hook cases ') as tmp:
    root = Path(tmp)
    command = [sys.argv[1], '--no-sandbox', '--headless', '--user-data-dir=' + tmp]

    def fixture(name, content):
        path = root / name
        # Replay checks compare the original bytes, including the line endings.
        path.write_bytes(content.encode('utf-8'))
        return path

    catalog_run = invoke('--dump-idl-catalog')
    catalog = json.loads(catalog_run.stdout)
    entries = {m['name']: m for m in catalog['members']}
    check(catalog_run.returncode == 0 and catalog['schema'] == 1 and
          len(catalog['definitions']) > 2000, 'build catalog export')
    check(entries['Window.location#set']['location'] == 'instance'
          and entries['Navigator.userAgent#get']['mixin'] == 'NavigatorID'
          and entries['Storage.[[GetNamed]]']['kind'] == 'interceptor'
          and entries['WebSocket.constructor']['kind'] == 'constructor'
          and entries['NodeList.[[GetIndexed]]']['kind'] == 'interceptor',
          'resolved IDL sources, special operations and constructors')
    check(any(m.get('fastApi') for m in entries.values()) and
          any(m.get('cachedAccessor') for m in entries.values()), 'IDL fast path annotations')

    check('AudioParamMap.entries' in entries and 'FontFaceSet.size#get' in entries
          and any(d.get('forTesting') for d in catalog['definitions']), 'collection members and test flags')
    unsupported = invoke('--hook-idl-all')
    check(unsupported.returncode > 0 and b'interception is unavailable' in unsupported.stderr,
          'unsupported runtime interception fails explicitly')
    settings = fixture('browser settings.json', json.dumps({
        'args': ['--zebkit-run-preload=missing.js', '--user-agent=HookTest/1.0']}))
    first = fixture('one.js', 'globalThis.order = [1]')
    second = fixture('two.js', 'globalThis.order.push(2)')
    page = fixture('first page.html', '''<script>
        globalThis.first = [globalThis.order, navigator.userAgent];
        const worker = new Worker(URL.createObjectURL(new Blob(['postMessage(1); close()'])));
        globalThis.ready = new Promise(resolve => {
          worker.onmessage = () => setTimeout(() => resolve(first), 150);
        });
        </script><iframe srcdoc="<b>child</b>"></iframe>''')
    fixture('shared.mjs', 'export const topic = "observer";')
    fixture('hook.json', '{"name":"observer","browser":"./one.mjs"}')
    fixture('one.mjs', """
        import {topic} from './shared.mjs';
        export default view => zebkit.log(topic, {ready: true});
    """)
    last = fixture('two.mjs', """
        zebkit.onViewCreated(view => {
          view.on('load', async event => {
            if (event !== 'finished') return;
            try { zebkit.log('first', await view.evaluate('globalThis.ready')); }
            finally { zebkit.quit(); }
          });
        });
    """)
    wasm = root / 'module.wasm'
    # (module (func (export "on_view_created") unreachable))
    wasm.write_bytes(bytes.fromhex('0061736d01000000 010401600000 03020100 0713010f')
                     + b'on_view_created' + bytes.fromhex('0000 0a05010300000b'))
    log = root / 'hook events.jsonl'
    result = invoke(f'--settings={settings}', f'--preload={first}', f'--preload={second}',
                    f'--hook={root}', f'--hook={wasm}', f'--hook={last}', f'--hook-log={log}',
                    '--', page.as_uri())
    spaced = invoke('--hook', str(fixture('space.mjs', 'export default () => zebkit.quit();')))
    check(spaced.returncode == 0, 'space separated hook argument')
    missing = invoke('--hook')
    check(missing.returncode and b'--hook' in missing.stderr and b'--zebkit-run-' not in missing.stderr,
          'public option in missing argument error')
    check(result.returncode == 0, 'browser plugins exit normally', result.stderr[-800:] if result.returncode else None)
    events = [json.loads(line) for line in log.read_bytes().splitlines()]
    check([e['seq'] for e in events] == list(range(1, len(events)+1)) and
          len({e['session_id'] for e in events}) == 1, 'ordered session log')
    contexts = {e['topic']: e for e in events if e['process'] != 'browser'}
    check({'frame.created', 'worker.created', 'subframe.created'} <= contexts.keys(),
          'main frame, subframe and worker send real context events', list(contexts))
    check(type(contexts['worker.created']['worker_id']) is int and
          type(contexts['frame.created']['frame_id']) is int, 'context IDs are JSON integers')
    check(all('origin' not in row and 'duration_us' not in row for row in events),
          'omit unavailable diagnostics')
    released = contexts.get('worker.released', {})
    check(released.get('process') == 'worker' and
          all(released[k] == contexts['worker.created'][k] for k in ('payload', 'pid')),
          'worker exit is correlated with creation')
    check(all(e['config_version'] == 1 and e['pid'] != events[0]['pid'] for e in contexts.values())
          and contexts.get('worker.created', {}).get('process') == 'worker',
          'logs carry the renderer process and configuration version')
    check([e['topic'] for e in events if e['process'] == 'browser'][:5] ==
          ['session.start', 'view.created', 'observer', 'plugin.error', 'first'],
          'multiple plugins run in order and a WASM trap is isolated')
    check(any(e['topic'] == 'first' and e['payload'] == [[1, 2], 'HookTest/1.0']
              for e in events), 'preloads precede the first page script and settings apply')
    stop = fixture('stop.mjs', 'export default () => zebkit.quit();')
    samples = root / 'wasm.jsonl'
    plugins = []
    for name, code in [('valid', logging_wasm(b'\x04')),
                       ('oversized', logging_wasm(b'\x81\x80\x04')),
                       ('private', logging_wasm(b'\x04', memory=False))]:
        file = root / (name + '.wasm')
        file.write_bytes(code)
        plugins.append('--hook=' + str(file))
    attempt = invoke(*plugins, '--hook=' + str(stop), '--hook-log=' + str(samples))
    check(attempt.returncode == 0, 'bad WASM log calls do not crash the host')
    rows = {row['plugin']: row for row in map(json.loads, samples.read_bytes().splitlines())}
    check(rows.get('valid.wasm', {}).get('payload') == 'λ', 'positive WASM view ID and UTF-8 payload')
    check(all(rows.get(name + '.wasm', {}).get('topic') == 'plugin.error'
              for name in ('oversized', 'private')), 'reject WASM log overflow and missing exported memory')
    after = invoke('--hook=' + str(stop), '--', '--hook=missing.mjs')
    check(after.returncode == 0, 'tokens after -- never register plugins')
    bad = fixture('bad.mjs', 'throw new Error("bad registration");')
    for flag, reason in [('hook=missing.mjs', 'cannot read'), ('preload=missing.js', 'cannot read'),
                         ('hook=' + str(bad), 'bad registration'),
                         ('hook=' + str(fixture('broken.json', '{}')), 'browser entry'),
                         ('hook-replay=' + str(log), 'cannot be combined')]:
        result = invoke('--' + flag, '--hook-log=stderr')
        check(result.returncode > 0 and reason.encode() in result.stderr and
              b'view.created' not in result.stderr, 'startup rejects ' + flag, result.stderr[-400:])
    retry = fixture('retry.mjs', '''
        if (globalThis.loaded) throw Error('expected reload failure');
        globalThis.loaded = true;
        export default () => {
            try { zebkit.reloadHooks(); }
            catch (error) { zebkit.log('handled', {reason: String(error)}); }
            zebkit.quit();
        };
    ''')
    handled = invoke('--hook=' + str(retry), '--hook-log=stderr')
    check(handled.returncode == 0 and b'"topic":"handled"' in handled.stderr
          and b'expected reload failure' in handled.stderr and b'Uncaught (in promise)' not in handled.stderr,
          'caught registration error does not fail the process')
    pages = fixture('pages.mjs', """
        let count = 0;
        export default view => {
          view.setPopupPolicy('allow');
          zebkit.log('created.' + ++count, {target:view.targetId});
        };
    """)
    with Engine([*command, '--disable-popup-blocking', f'--hook={pages}',
                 f'--preload={first}', '--hook-log=stderr']) as engine:
        client = Cdp(engine.url)
        try:
            target, session = client.page()
            created = engine.said('"created.2"', seconds=3)
            check(created and target in created, 'CDP-created view reaches plugins')
            client.call('Page.navigate', {'url': 'data:text/html,<title>Dynamic</title>'}, session=session)
            client.event('Page.loadEventFired', session=session)
            check(client.evaluate('globalThis.order', session) == [1], 'preload on a CDP view')
            client.evaluate("window.open('about:blank');true", session)
            check(engine.said('"created.3"', seconds=3) is not None, 'popup reaches plugins')
            check(len([line for line in engine.lines if '"topic":"created.' in line]) == 3,
                  'one callback per initial, CDP and popup view')
            context = client.call('Target.createBrowserContext')['browserContextId']
            isolated = client.call('Target.createTarget', {'browserContextId': context,
                'url': 'data:text/html,<script>globalThis.seen=JSON.stringify(globalThis.order??null)</script>'})['targetId']
            created = engine.said('"created.4"', seconds=3)
            check(created and isolated in created, 'new browser context also notifies the plugin')
            isolated_session = client.call('Target.attachToTarget',
                {'targetId': isolated, 'flatten': True})['sessionId']
            client.call('Runtime.enable', session=isolated_session)
            # Target creation can return while the initial blank document is
            # still active. The first inline script records even a missing
            # preload as the string "null", so later injection cannot pass.
            deadline = time.monotonic() + 5
            while True:
                snapshot = client.evaluate('globalThis.seen', isolated_session)
                if snapshot is not None or time.monotonic() >= deadline:
                    break
                time.sleep(.02)
            check(snapshot == '[1]', 'isolated target first script', snapshot)
            client.call('Target.disposeBrowserContext', {'browserContextId': context})
        finally:
            client.close()

    viewer('--hook-replay', str(fixture('large.jsonl', 'x'*80000+'\n{"topic":"last"}')), replay='long-line')
    viewer()
    viewer('--hook-replay=' + str(fixture('replay.jsonl', 'bad line\n{"future":1}')), replay=True)

    viewer('--hook-replay=' + str(fixture('long.jsonl', '{}\n' * 5017)), replay='overflow')

sys.exit(finish())
