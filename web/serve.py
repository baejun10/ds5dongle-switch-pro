"""Offline static server. Binds only to this computer; no packages needed."""
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler
from functools import partial
from pathlib import Path
import argparse
import errno
import socket
import urllib.request
import webbrowser
import sys
import json
import secrets
import threading
import zipfile
import types
from urllib.parse import urlsplit, parse_qs

sys.path.insert(0, str(Path(__file__).resolve().parent))
from updater import Updater


class ConfigHandler(SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header('Cache-Control', 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        super().end_headers()

    def reply(self, code, value):
        data = json.dumps(value, ensure_ascii=False).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def allowed(self, authenticated=True):
        port = self.server.server_port
        hosts = {f'127.0.0.1:{port}', f'localhost:{port}'}
        if self.headers.get('Host') not in hosts or self.headers.get('Origin') not in (None, *('http://' + h for h in hosts)):
            self.reply(403, {'error': '只允许本机配置页面访问更新接口'})
            return False
        if authenticated and not secrets.compare_digest(self.headers.get('X-DS5-Update-Token', ''), self.server.updater.token):
            self.reply(403, {'error': '更新会话已变化，请刷新页面'})
            return False
        return True

    def do_GET(self):
        route = urlsplit(self.path)
        if not route.path.startswith('/api/updates/'):
            return super().do_GET()
        if not self.allowed(authenticated=route.path != '/api/updates/state'):
            return
        updater = self.server.updater
        try:
            query = parse_qs(route.query)
            if route.path == '/api/updates/state':
                self.reply(200, {'token': updater.token, 'version': updater.local_version(), 'runtime_version': updater.runtime_version,
                                 'update_error': getattr(self.server, 'update_error', None)})
            elif route.path == '/api/updates/check':
                self.reply(200, updater.check(query.get('refresh') == ['1']))
            elif route.path == '/api/updates/versions':
                self.reply(200, updater.versions(query.get('refresh') == ['1']))
            elif route.path == '/api/updates/release':
                self.reply(200, updater.release_info(query.get('tag', [''])[0]))
            elif route.path in ('/api/updates/firmware', '/api/updates/package'):
                update = updater.prepared_update(query.get('id', [''])[0])
                if route.path.endswith('/firmware'):
                    name, data = 'firmware.bin', update['image']
                else:
                    name, data = update['packages'][query.get('kind', ['firmware'])[0]]
                self.send_response(200)
                self.send_header('Content-Type', 'application/octet-stream')
                self.send_header('Content-Length', str(len(data)))
                self.send_header('Content-Disposition', f'attachment; filename="{name}"')
                self.end_headers()
                self.wfile.write(data)
            else:
                self.reply(404, {'error': '没有这个更新接口'})
        except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
            self.reply(502, {'error': str(error)})

    def do_POST(self):
        if not self.path.startswith('/api/updates/'):
            self.reply(404, {'error': '没有这个接口'})
            return
        if not self.allowed():
            return
        try:
            size = int(self.headers.get('Content-Length', '0'))
            if not 0 < size <= 4096:
                raise ValueError('更新请求大小无效')
            body = json.loads(self.rfile.read(size))
            if not isinstance(body, dict):
                raise ValueError('更新请求格式无效')
            if self.path == '/api/updates/prepare':
                self.reply(200, self.server.updater.prepare(body.get('tag', '')))
            elif self.path == '/api/updates/apply':
                tag = self.server.updater.install_app(body.get('id', ''))
                self.reply(200, {'version': tag, 'restart': True})
                self.wfile.flush()
                self.server.restart_after_update = True
                threading.Thread(target=self.server.shutdown, daemon=True).start()
            else:
                self.reply(404, {'error': '没有这个更新接口'})
        except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
            self.reply(400, {'error': str(error)})

class LocalServer(ThreadingHTTPServer):
    # HTTPServer's SO_REUSEADDR can allow multiple live listeners on Windows.
    allow_reuse_address = False

    def server_bind(self):
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        super().server_bind()


def reload_server(server, root):
    """Keep the localhost listening socket while replacing the installed
    handlers. This avoids a port-rebind race and preserves the browser URL."""
    previous = sys.modules.get('updater')
    backend = types.ModuleType('updater')
    backend.__file__ = str(root / 'updater.py')
    try:
        exec(compile((root / 'updater.py').read_bytes(), backend.__file__, 'exec'), backend.__dict__)
        sys.modules['updater'] = backend
        handlers = types.ModuleType('ds5_updated_server')
        handlers.__file__ = str(root / 'serve.py')
        exec(compile((root / 'serve.py').read_bytes(), handlers.__file__, 'exec'), handlers.__dict__)
        replacement = backend.Updater(root)
    except Exception:
        if previous is not None:
            sys.modules['updater'] = previous
        raise
    server.updater = replacement
    server.RequestHandlerClass = partial(handlers.ConfigHandler, directory=str(root))
    server.restart_after_update = False
    server.update_error = None

def existing_config(url, root):
    """Reuse only identical UI assets; older tools may still own port 8765."""
    try:
        with urllib.request.urlopen(url + '/config.js', timeout=2) as response:
            config = response.read(262144)
        if not config.startswith(b'// Byte offsets come from the packed config_body'):
            return 'foreign'
    except (OSError, ValueError):
        return 'foreign'
    for name in ('config.js', 'dashboard.js', 'dashboard.css', 'index.html', 'updates.js', 'version.json', 'serve.py', 'updater.py'):
        if not (root / name).is_file():
            continue
        try:
            with urllib.request.urlopen(url + '/' + name, timeout=2) as response:
                if response.read(262144) != (root / name).read_bytes():
                    return 'outdated'
        except (OSError, ValueError):
            return 'outdated'
    return 'same'


def select_server(root, ports=range(8765, 8776)):
    for port in ports:
        url = f'http://127.0.0.1:{port}'
        try:
            server = LocalServer(('127.0.0.1', port), partial(ConfigHandler, directory=str(root)))
            server.updater = Updater(root)
            server.restart_after_update = False
            server.update_error = None
            return server, f'http://127.0.0.1:{server.server_port}'
        except OSError as error:
            if error.errno not in (errno.EADDRINUSE, 10048) and getattr(error, 'winerror', None) != 10048:
                raise
        existing = existing_config(url, root)
        if existing == 'same':
            return None, url
        # Any occupied port may belong to another application or an older
        # launcher. Leave that service running and try the next local port.
    raise SystemExit('No available DS5 configuration port. Ports 8765-8775 are occupied; close an unused local service and try again.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--no-browser', action='store_true')
    args = parser.parse_args()
    server, url = select_server(Path(__file__).parent)
    if server is None:
        print('DS5 local config is already running: ' + url, flush=True)
        if not args.no_browser:
            webbrowser.open(url)
        raise SystemExit(0)
    print('DS5 local config: ' + url + ' (Ctrl+C to stop)', flush=True)
    if not args.no_browser:
        webbrowser.open(url)
    try:
        while True:
            server.serve_forever()
            if not server.restart_after_update:
                break
            try:
                reload_server(server, Path(__file__).resolve().parent)
            except Exception as error:
                # A failed handler import must leave the previous service and
                # installation usable. Keep the rejected files for inspection.
                root = Path(__file__).resolve().parent
                backup = root.with_name('web.update-backup')
                if backup.is_dir():
                    import os
                    import tempfile
                    rejected = Path(tempfile.mkdtemp(prefix='.ds5-rejected-', dir=root.parent))
                    rejected.rmdir()
                    os.replace(root, rejected)
                    os.replace(backup, root)
                server.restart_after_update = False
                server.update_error = '配置工具更新未能加载，已恢复原版本：' + str(error)
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
