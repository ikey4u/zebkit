"""Connect a Linux app's current document to a child MCP adapter.

Use paired_client on the engine thread and keep pumping the application loop.
Pass the returned child's stdin and stdout to the trusted MCP client. The
operator selects the adapter executable, policy, and approval UI.
"""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import queue
import socket
import struct
import subprocess
import tempfile
import threading

import zebkit


def _dispatch(grant, approve, request, replies):
    name, args = request['name'], request['arguments']

    def done(result, error):
        replies.put({'result': result, 'error': error})

    def authorize(tools, error):
        if error:
            return done(None, error)
        tool = next((item for item in tools if item['name'] == name), None)
        if not tool:
            return done(None, 'tool not granted')
        approved = False
        if tool['confirm'] and approve:
            try:
                approved = approve(name, args.copy()) is True
            except Exception:
                return done(None, 'approval failed')
        try:
            grant.call(name, args, done, approved=approved)
        except (ValueError, zebkit.Error):
            done(None, 'request refused')

    grant.call('list', {}, done if name == 'list' else authorize)


def _serve(connection, grant, approve, stopped):
    try:
        with connection.makefile('rwb') as stream:
            while not stopped.is_set():
                line = stream.readline(512 * 1024)
                if not line.endswith(b'\n'):
                    return
                request = json.loads(line)
                if set(request) != {'name', 'arguments'} or not isinstance(request['name'], str) or not isinstance(request['arguments'], dict):
                    return
                replies = queue.Queue()

                def dispatch():
                    if not stopped.is_set():
                        _dispatch(grant, approve, request, replies)

                if not zebkit.post(dispatch):
                    return
                while not stopped.is_set():
                    try:
                        answer = replies.get(timeout=.1)
                        break
                    except queue.Empty:
                        continue
                else:
                    return
                stream.write(json.dumps(answer, ensure_ascii=False).encode() + b'\n')
                stream.flush()
    except (OSError, ValueError, KeyError, TypeError):
        return
    finally:
        stopped.set()
        zebkit.post(grant.close)


@contextmanager
def paired_client(view, policy, adapter, approve=None, *, commands=None):
    """Pair one child by PID and UID. Reject actions without an approval UI."""
    if not hasattr(socket, 'SO_PEERCRED'):
        raise NotImplementedError('This pairing example requires Linux SO_PEERCRED')
    with tempfile.TemporaryDirectory() as directory, socket.socket(socket.AF_UNIX) as listener:
        address = str(Path(directory) / 'host.sock')
        listener.bind(address)
        listener.listen(1)
        listener.settimeout(5)
        with view.expose(policy, commands=commands) as grant, subprocess.Popen(
                [adapter, '--attach=' + address], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, text=True) as child:
            try:
                connection, _ = listener.accept()
                listener.close()
                with connection:
                    credentials = connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
                    pid, uid, _ = struct.unpack('3i', credentials)
                    if pid != child.pid or uid != os.getuid():
                        raise PermissionError('unexpected adapter')
                    stopped = threading.Event()

                    thread = threading.Thread(target=_serve, args=(connection, grant, approve, stopped),
                                              daemon=True)
                    thread.start()
                    try:
                        yield child
                    finally:
                        stopped.set()
                        connection.shutdown(socket.SHUT_RDWR)
                        thread.join(timeout=1)
            finally:
                if child.poll() is None:
                    child.terminate()
