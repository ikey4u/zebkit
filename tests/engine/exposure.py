"""Document-bound tool grants. Set ZEBKIT_TEST_ATTACH to exercise an MCP binary too."""
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import threading

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import Server, check, finish, must_wait, pump, zebkit  # noqa: E402


def call(session, name, approved=False, **arguments):
    answers = []
    session.call(name, arguments, lambda result, error: answers.append((result, error)), approved=approved)
    must_wait(lambda: answers, name)
    assert len(answers) == 1
    return answers[0]


def attach(binary, directory, view):
    path = str(Path(directory) / 'host.sock')
    invalid = subprocess.run([binary, '--attach=' + path, '--headless'], capture_output=True, timeout=5)
    check(invalid.returncode == 2 and b'no other switches' in invalid.stderr, 'attach refuses engine switches')
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'examples/hooks/host'))
    from paired import paired_client
    from draft import draft_client

    def request(method, **params):
        message = {'jsonrpc': '2.0', 'id': 1, 'method': method, 'params': params}
        print(json.dumps(message), file=client.stdin, flush=True)
        must_wait(lambda: select.select([client.stdout], [], [], 0)[0], 'adapter response')
        return json.loads(client.stdout.readline())


    denied = subprocess.run([binary, '--', '--zebkit-log-contexts'], capture_output=True, timeout=5)
    check(denied.returncode == 2 and b'refused' in denied.stderr, 'MCP rejects internal diagnostic switches')
    saved = []
    save = zebkit.AppCommand({'title': str}, {'saved': bool}, lambda title: saved.append(title) or {'saved': True})
    with paired_client(view, {'version': 1, 'profile': 'interactive'}, binary,
                       approve=lambda name, args: name == 'app.save' and args.get('title') != 'deny',
                       commands={'app.save': save}) as client:
        check(request('tools/list')['error']['code'] == -32600, 'requires initialization or a version')
        discovery = request('server/discover')['result']
        check('current document' in discovery['instructions'], 'attach describes document-scoped access')
        key = 'io.modelcontextprotocol/protocolVersion'
        check(request('tools/list', _meta={key: 'bad'})['error']['code'] == -32022, 'unknown version rejected')
        modern = request('tools/list', _meta={key: discovery['supportedVersions'][0]})
        check(modern['result']['resultType'] == 'complete', 'versioned tool listing')
        check(request('initialize', protocolVersion='2025-11-25')['result']['protocolVersion'] == '2025-11-25',
              'older clients can initialize')
        check(request('tools/call', name='app.save', arguments=[])['error']['code'] == -32602,
              'invalid arguments leave the session open')
        listing = request('tools/list')
        check({t['name'] for t in listing['result']['tools']} ==
              {'page_read', 'page_click', 'page_type', 'page_scroll', 'navigation_result', 'event_counts', 'app.save'},
              'attach lists the paired document tools only')
        tool = next(t for t in listing['result']['tools'] if t['name'] == 'app.save')
        check(tool['inputSchema']['required'] == ['title'] and tool['outputSchema']['required'] == ['saved'],
              'adapter exposes host command schemas')
        check('error' in request('tools/call', name='app.save', arguments={'title': 'deny'}),
              'host can reject commands')
        check('error' in request('tools/call', name='app.save', arguments={'title': 3}),
              'invalid arguments never reach the command')
        result = request('tools/call', name='app.save', arguments={'title': 'demo'})
        check(result['result']['structuredContent'] == {'saved': True} and saved == ['demo'],
              'only the approved application command ran')
        answer = request('tools/call', name='page_read')
        check(answer['result']['structuredContent']['untrusted'], 'attached read is untrusted')
        error = request('tools/call', name='page_type', arguments={'ref': 'e1', 'text': 'a'}, approved=True)
        check('approval' in error['error']['message'], 'client cannot supply its own approval')
        client.stdin.close()
        check(client.wait(timeout=5) == 0, 'adapter disconnects normally')

    def confirm(title):
        if title == 'broken':
            raise RuntimeError('approval UI unavailable')
        return title == 'draft'

    with draft_client(view, binary, confirm, lambda title: 'id-' + title) as client:
        request('initialize', protocolVersion='2025-11-25')
        check([t['name'] for t in request('tools/list')['result']['tools']] == ['app.save_draft'],
              'draft example exposes exactly one command')
        check('error' in request('tools/call', name='page_read'), 'draft adapter cannot read the page')
        check('error' in request('tools/call', name='app.save_draft', arguments={'title': 'broken'}),
              'approval handler exception ends the call')
        reply = request('tools/call', name='app.save_draft', arguments={'title': 'draft'})
        check(reply['result']['structuredContent'] == {'draft_id': 'id-draft'}, 'confirmed draft result')


def commands_only(view):
    invoked = []

    def save(title):
        invoked.append(title)
        return {'saved': True}

    def revoke():
        grant.revoke()
        return {'secret': 'private'}

    commands = {
        'app.save': zebkit.AppCommand({'title': str}, {'saved': bool}, save),
        'app.invalid': zebkit.AppCommand({}, {'ok': bool}, lambda: {'ok': 1}),
        'app.end': zebkit.AppCommand({}, {'secret': str}, revoke),
    }
    policy = {'version': 1, 'profile': 'custom', 'tools': []}
    with view.expose({**policy, 'callsPerSecond': 1, 'maxResultBytes': 8}, commands=commands) as grant:
        check(call(grant, 'app.save', True, title='large') == (None, 'result too large'), 'cap app result')
        check(call(grant, 'app.save', True, title='limited')[1] == 'rate limit exceeded' and invoked == ['large'],
              'excess command rejected before execution')
        invoked.clear()
    with view.expose(policy, commands=commands) as grant:
        check({tool['name'] for tool in call(grant, 'list')[0]} == set(commands), 'only host commands')
        check(call(grant, 'page_read', True)[1] == 'tool not granted', 'no implicit page access')
        check(call(grant, 'app.save', title='deny')[1] == 'host approval required', 'deny without approval')
        check(call(grant, 'app.save', True, title='x', extra=1)[1] and not invoked, 'reject extra fields')
        check(call(grant, 'app.invalid', True) == (None, 'application command failed'),
              'wrong output type withheld')
        check(grant.restrict(['app.end']) and not grant.restrict(['app.save']), 'command narrowing is final')
        check(call(grant, 'app.save', True, title='removed')[1] and not invoked, 'removed command cannot run')
        check(call(grant, 'app.end', True) == (None, 'session revoked'), 'revocation withholds result')


def exercise(view, base):
    loaded = []
    view.on_load(lambda event, url: loaded.append(url) if event == zebkit.LOAD_FINISHED else None)
    view.load(base + '/first')
    must_wait(lambda: base + '/first' in loaded, 'first page')
    for policy in ({'version': 2, 'profile': 'full'}, {'profile': 'bad'},
                   {'profile': 'telemetry', 'tools': ['page_read']},
                   {'profile': 'full', 'origins': ['https://another.invalid']},
                   {'profile': 'full'}, {'profile': 'custom'},
                   {'profile': 'interactive', 'callsPerSecond': 0},
                   {'profile': 'interactive', 'maxResultBytes': '10'},
                   {'profile': 'custom', 'tools': ['page_read', 'eval']},
                   {'profile': 'custom', 'hooks': ['unsupported']}):
        try:
            view.expose({'version': 1, **policy}).close()
            check(False, 'refuse invalid policy', policy)
        except zebkit.Error:
            check(True, 'refuse invalid policy', policy)
    commands_only(view)
    diagnostics = {'version': 1, 'profile': 'telemetry'}
    with view.expose({**diagnostics, 'maxResultBytes': 8}) as limited:
        check(call(limited, 'navigation_result') == (None, 'result too large'), 'cap diagnostic output')
    with view.expose({**diagnostics, 'callsPerSecond': 1}) as limited:
        check(call(limited, 'event_counts')[0] == {'sameDocument': 0, 'cancelled': 0}, 'fresh counts')
        check(call(limited, 'navigation_result')[1] == 'rate limit exceeded', 'shared operation budget')
        view.load(base + '/first#fragment')
        pump(1.1)
        check(call(limited, 'event_counts')[0] == {'sameDocument': 1, 'cancelled': 0},
              'budget resets and counters survive fragment navigation')
    with view.expose({'version': 1, 'profile': 'interactive', 'maxResultBytes': 20}) as limited:
        check(call(limited, 'page_read') == (None, 'result too large'), 'cap async page output')
    with view.expose(diagnostics) as grant:
        check(call(grant, 'navigation_result')[0] == {'state': 'finished'}, 'navigation state')
        check(call(grant, 'page_read', True)[1] == 'tool not granted', 'telemetry grants no page content')
        answers = []
        grant.call('list', {}, lambda result, reason: answers.append(reason))
        check(not answers, 'list completion is deferred')
        grant.close()
        must_wait(lambda: answers, 'revoke before delivery')
        check(answers == ['session revoked'], 'revocation wins over outstanding list')
    with view.expose({'version': 1, 'profile': 'interactive'}) as session:
        check(all(not session.restrict(bad) for bad in (None, 42, 'page_click', {}, [None])),
              'invalid restriction inputs leave the grant alone')
        replies = {}
        for name in ('list', 'check', 'event_counts', 'navigation_result', 'page_click'):
            session.call(name, {}, lambda result, error, key=name: replies.update({key: (result, error)}))
        check(not replies and session.restrict(['event_counts']), 'narrow before queued replies')
        must_wait(lambda: len(replies) == 5, 'queued responses after restriction')
        check(replies['check'] == (True, None), 'restriction keeps the grant alive')
        check(replies['list'] == ([{'name': 'event_counts', 'confirm': False}], None),
              'delayed list reflects current permissions')
        check(replies['event_counts'][1] is None and replies['navigation_result'] == (None, 'tool not granted'),
              'withhold only a removed tool result')
        check(replies['page_click'] == (None, 'host approval required'), 'refusal survives narrowing')
        answers = []
        session.call('page_read', {}, lambda result, error: answers.append(error))
        session.close()
        must_wait(lambda: answers, 'close after rejection')
        check(answers == ['tool not granted'], 'close cannot change a refusal')

    grant = view.expose(diagnostics)
    answers = []
    def close_from_callback(result, error):
        grant.close()
        answers.append(error)
    grant.call('page_click', {}, close_from_callback)
    check(not answers, 'validation errors are deferred')
    must_wait(lambda: answers, 'callback close')
    check(answers == ['tool not granted'], 'callback may release the grant')
    with view.expose({'version': 1, 'profile': 'custom', 'tools': ['page_read'], 'origins': [base]}) as read:
        snapshot, error = call(read, 'page_read')
        check(not error and snapshot['untrusted'] and len(snapshot['elements']) == 2,
              'read main frame without password or subframe controls', error)
        button, field = [e['ref'] for e in snapshot['elements']]
        check(call(read, 'page_click', True, ref=button)[1] == 'tool not granted', 'cannot expand custom grant')
    if os.environ.get('ZEBKIT_TEST_ATTACH'):
        with tempfile.TemporaryDirectory() as tmp:
            attach(os.environ['ZEBKIT_TEST_ATTACH'], tmp, view)
    with view.expose({'version': 1, 'profile': 'interactive'}) as grant:
        check(call(grant, 'page_click', True, ref=button)[1] == 'invalid or stale reference', 'refs are per session')
        snapshot, error = call(grant, 'page_read')
        button, field = [e['ref'] for e in snapshot['elements']]
        check(call(grant, 'page_click', ref=button)[1] == 'host approval required', 'default deny on click')
        check(call(grant, 'page_type', True, ref=field, text="abc' );")[0] == {'done': True}, 'approved literal input')
        check(call(grant, 'page_click', True, ref=button)[0] == {'done': True}, 'approved click')
        check("abc' );" in call(grant, 'page_read')[0]['text'], 'actions reached the correct page')
        check(call(grant, 'page_click', True, ref=button)[1] == 'invalid or stale reference', 'old read discarded')
        check(call(grant, 'page_scroll', deltaY=40)[0] == {'done': True}, 'bounded scroll')
        check(call(grant, 'page_read', selector='iframe')[1] == 'unexpected argument', 'reject selectors')
        check(grant.restrict(['page_read']), 'narrow an existing grant')
        check(not grant.restrict(['page_read', 'page_click']), 'cannot regrant a removed tool')
        check(call(grant, 'page_click', True, ref=button)[1] == 'tool not granted',
              'approval cannot override narrowed scope')
        changed = []
        view.evaluate("""(() => {
            const section = document.createElement('section');
            section.innerHTML = '<input type=email><div contenteditable=true>edit</div>';
            section.addEventListener('change', () => { section.dataset.changed = 'yes'; });
            document.body.appendChild(section);
            return true;
        })()""", lambda value, error: changed.append(value))
        must_wait(lambda: changed, 'additional controls')
        with view.expose({'version': 1, 'profile': 'interactive'}) as form:
            fields = call(form, 'page_read')[0]['elements']
            for element, text in zip(fields[-2:], ('sample@example.org', 'updated')):
                check(call(form, 'page_type', True, ref=element['ref'], text=text)[0] == {'done': True},
                      'type into ' + element['tag'])
            view.evaluate("document.querySelector('section').dataset.changed", lambda v, e: changed.append(v))
            must_wait(lambda: len(changed) == 2, 'change event')
            check(changed[-1] == 'yes' and 'updated' in call(form, 'page_read')[0]['text'], 'change and editable text')
        pending = []
        other = view.expose({'version': 1, 'profile': 'interactive'})
        other.call('page_read', {}, lambda value, error: pending.append(error))
        other.close()
        other.close()
        pump(.1)
        check(pending == ['session revoked'], 'close settles pending callback exactly once')
        with view.expose({'version': 1, 'profile': 'telemetry', 'ttlSeconds': 1}) as short:
            pump(1.1)
            check(call(short, 'list')[1] == 'session revoked', 'expires without activity')
        view.load(base + '/second')
        must_wait(lambda: base + '/second' in loaded, 'second page')
        check(call(grant, 'list')[1] == 'session revoked', 'same-origin new document invalidates grant')


server = Server(b"""<button onclick="this.textContent=document.querySelector('input').value">Copy</button>
<input type=text><input type=password><iframe srcdoc="<button>Child</button>"></iframe>""")
try:
    with tempfile.TemporaryDirectory() as root:
        assert zebkit.init([sys.argv[0], '--no-sandbox', '--headless', '--user-data-dir=' + root]) == 0
        try:
            created = []
            zebkit.on_view_created(created.append)
            view = zebkit.View()
            zebkit.on_view_created(None)
            check(created == [view] and created[0] is view, 'creation observer sees the same Python object')
            nested = []
            def observe(new):
                nested.append(new)
                if len(nested) == 1:
                    nested.append(zebkit.View())
                    new.load(server.base + '/override')
            zebkit.on_view_created(observe)
            outer = zebkit.View(server.base + '/original')
            zebkit.on_view_created(None)
            check(nested[0] is outer and nested[1] is nested[2] and nested[1] is not outer, 'nested identity')
            must_wait(lambda: outer.url == server.base + '/override', 'observer redirect')
            check(outer.url.endswith('/override'), 'observer redirect supersedes initial URL')
            exercise(view, server.base)
            policy = {'version': 1, 'profile': 'telemetry'}
            held = view.expose(policy)
            abandoned = [view.expose(policy)]
            worker = threading.Thread(target=abandoned.clear)
            worker.start()
            worker.join()
            must_wait(lambda: len(view._exposures) == 1, 'worker finalizer released on engine thread')
            check(len(view._exposures) == 1, 'cross-thread release happens exactly once')
        finally:
            zebkit.shutdown()
        check(not view._exposures and not held.restrict([]), 'shutdown retires a retained grant')
        held.close()
        held.close()
finally:
    server.close()
sys.exit(finish())
