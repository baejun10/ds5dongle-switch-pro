"""Exercise updater integrity, local API boundaries and directory rollback."""
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
from urllib.request import Request, urlopen
from urllib.error import HTTPError
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'web'))
import updater
spec = importlib.util.spec_from_file_location('update_server', ROOT / 'web/serve.py')
server_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(server_module)


def archive(files, **metadata):
    result = io.BytesIO()
    manifest = {'version': 'v0.1.0-alpha.17', 'firmware_revision': 'r17',
                'update_protocol': 1, 'local_preview': False, 'uncommitted_source_snapshot': False, **metadata,
                'files': {name: {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()} for name, data in files.items()}}
    with zipfile.ZipFile(result, 'w', zipfile.ZIP_DEFLATED) as target:
        for name, data in files.items():
            target.writestr(name, data)
        target.writestr('manifest.json', json.dumps(manifest))
    return result.getvalue()


class UpdateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name) / 'web'
        self.root.mkdir()
        (self.root / 'version.json').write_text('{"version":"0.1.0-alpha.16"}')
        (self.root / 'old.txt').write_text('previous installation')
        self.urls = []
        self.files = {name: ('new ' + name).encode() for name in ('web/serve.py', 'web/updater.py', 'web/dashboard.js',
                      'web/dashboard.css', 'web/config.js', 'web/index.html', 'web/updates.js')}
        self.files['web/version.json'] = b'{"version":"0.1.0-alpha.17","update_protocol":1}'
        self.image = b'BFNP' + bytes(4) + b'FCFG' + b'LCT616-DS5 3.18 Pro-dev1 r17\x00' + bytes(4100)
        self.packages = {'ds5dongle-switch-pro-lctech616-fs-v0.1.0-alpha.17.zip':
                         archive({'ds5dongle-lctech616.bin': self.image}, board='lctech616', usb_speed='fs'),
                         'ds5dongle-local-config-v0.1.0-alpha.17.zip': archive(self.files)}
        self.refresh_checksums()
        self.update = updater.Updater(self.root, self.fetch)

    def tearDown(self):
        self.temp.cleanup()

    def refresh_checksums(self):
        self.checksums = ''.join(f'{hashlib.sha256(data).hexdigest()}  {name}\n' for name, data in self.packages.items()).encode()

    def fetch(self, url, limit):
        self.urls.append(url)
        if url == updater.API_RELEASES + '?per_page=100':
            return json.dumps([{'tag_name':'v0.1.0-alpha.17','name':'r17','assets':[{'name':name} for name in [*self.packages,'SHA256SUMS.txt']]}]).encode()
        if url in (updater.API, updater.API_RELEASES + '/tags/v0.1.0-alpha.17'):
            return json.dumps({'tag_name': 'v0.1.0-alpha.17', 'name': 'alpha.17 / r17',
                               'body': 'test release', 'assets': [{'name': name} for name in [*self.packages, 'SHA256SUMS.txt']]}).encode()
        self.assertTrue(url.startswith(updater.RELEASES + '/download/v0.1.0-alpha.17/'))
        return self.checksums if url.endswith('SHA256SUMS.txt') else self.packages[url.rsplit('/', 1)[1]]

    def prepare(self):
        return self.update.prepare('v0.1.0-alpha.17')

    def test_release_cache_version_and_verified_package(self):
        self.assertTrue(self.update.check()['app_update'])
        self.update.check()
        self.assertEqual(self.urls.count(updater.API), 1)
        prepared = self.prepare()
        self.assertEqual(prepared['sha256'], hashlib.sha256(self.image).hexdigest())
        self.assertEqual(prepared['revision'], 'r17')
        self.assertEqual(prepared['update_protocol'], 1)
        with self.assertRaises(ValueError):
            self.update.prepare('https://evil.example')
        with self.assertRaises(ValueError):
            self.update.prepared_update('wrong-id')

    def test_bad_outer_hash_never_prepares_or_changes_installation(self):
        self.packages[next(iter(self.packages))] += b'tampered'
        with self.assertRaisesRegex(ValueError, '校验'):
            self.prepare()
        self.assertIsNone(self.update.prepared)
        self.assertEqual((self.root / 'old.txt').read_text(), 'previous installation')

    def test_historical_backport_keeps_current_tool_version_independent(self):
        tag='v0.1.0-alpha.15'
        image=b'BFNP'+bytes(4)+b'FCFG'+b'LCT616-DS5 3.18 Pro-dev1 r15 u1-a15\x00'+bytes(4100)
        metadata={'version':tag,'firmware_revision':'r15','firmware_build':'u1-a15','tool_version':'0.1.0-alpha.17'}
        self.packages[f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip']=archive({'ds5dongle-lctech616.bin':image},board='lctech616',usb_speed='fs',**metadata)
        self.packages[f'ds5dongle-local-config-{tag}.zip']=archive(self.files,**metadata)
        self.refresh_checksums()
        normal=self.fetch
        def fetch(url,limit):
            if url==updater.API_RELEASES+'/tags/'+tag:
                return json.dumps({'tag_name':tag,'name':'r15','assets':[{'name':name} for name in [*self.packages,'SHA256SUMS.txt']]}).encode()
            if url.startswith(updater.RELEASES+'/download/'+tag+'/'):
                return self.checksums if url.endswith('SHA256SUMS.txt') else self.packages[url.rsplit('/',1)[1]]
            return normal(url,limit)
        self.update.fetch=fetch
        prepared=self.update.prepare(tag)
        self.assertEqual(prepared['revision'],'r15')
        self.assertEqual(prepared['firmware_build'],'u1-a15')
        self.assertEqual(prepared['transfer_protocol'],1)
        self.assertTrue(prepared['app_update'])
        self.assertEqual(self.update.install_app(prepared['id']),'v0.1.0-alpha.17')

    def test_version_list_filters_drafts_and_marks_missing_assets(self):
        normal=self.fetch
        def fetch(url,limit):
            if url==updater.API_RELEASES+'?per_page=100':
                return json.dumps([{'tag_name':'v0.1.0-alpha.9','assets':[]},
                                   {'tag_name':'v0.1.0-alpha.17','draft':True},
                                   {'tag_name':'../evil'},
                                   {'tag_name':'v0.1.0-alpha.16','name':'r16'}]).encode()
            return normal(url,limit)
        self.update.fetch=fetch
        entries=self.update.versions()['versions']
        self.assertEqual([item['tag'] for item in entries],['v0.1.0-alpha.16','v0.1.0-alpha.9'])
        self.assertFalse(entries[1]['available'])
        with self.assertRaises(ValueError):
            self.update.release_info('https://evil.example')

    def test_version_list_fallback_uses_only_official_release_links(self):
        def fetch(url,limit):
            if url.startswith(updater.API_RELEASES):
                raise HTTPError(url,403,'rate limit',{},None)
            self.assertIn(url,(updater.RELEASES,updater.RELEASES+'?page=2'))
            return b'<a href="/infinitytom/ds5dongle-switch-pro/releases/tag/v0.1.0-alpha.15">r15</a><a href="https://evil.example/releases/tag/v0.1.0-alpha.99">evil</a>'
        self.update.fetch=fetch
        self.assertEqual([item['tag'] for item in self.update.versions()['versions']],['v0.1.0-alpha.15'])

    def test_rate_limit_falls_back_to_official_release_page_and_checksums(self):
        regular = self.fetch
        def limited(url, limit):
            if url == updater.API:
                raise HTTPError(url, 403, 'rate limit', {}, None)
            if url == updater.RELEASES + '/latest':
                return b'<meta property="og:url" content="/infinitytom/ds5dongle-switch-pro/releases/tag/v0.1.0-alpha.17"><meta property="og:title" content="Release alpha.17 / r17"><div data-test-selector="body-content"><p>Changes</p></div>'
            return regular(url, limit)
        self.update.fetch = limited
        result = self.update.check()
        self.assertEqual(result['revision'], 'r17')
        self.assertEqual(result['notes'], 'Changes')

    def test_inner_hash_and_unsafe_archive_paths_are_rejected(self):
        data = archive({'file.txt': b'good'})
        target = io.BytesIO()
        with zipfile.ZipFile(io.BytesIO(data)) as source, zipfile.ZipFile(target, 'w') as result:
            for name in source.namelist():
                result.writestr(name, b'bad' if name == 'file.txt' else source.read(name))
        with self.assertRaisesRegex(ValueError, '校验'):
            updater.read_archive(target.getvalue())
        for path in ('../outside.py', '/root/evil', 'C:/evil', 'web/../evil', 'web\\evil.py'):
            with self.subTest(path=path), self.assertRaises(ValueError):
                updater.read_archive(archive({path: b'evil'}))

    def test_wrong_board_is_rejected(self):
        name = next(iter(self.packages))
        self.packages[name] = archive({'ds5dongle-lctech616.bin': self.image}, board='m0sdock', usb_speed='fs')
        self.refresh_checksums()
        with self.assertRaisesRegex(ValueError, '不适用'):
            self.prepare()

    def test_install_replaces_web_preserves_backup_and_unrelated_files(self):
        untouched = self.root.parent / 'my-settings.json'
        untouched.write_text('preserve')
        prepared = self.prepare()
        self.assertEqual(self.update.install_app(prepared['id']), prepared['tag'])
        self.assertEqual(self.update.local_version(), '0.1.0-alpha.17')
        self.assertEqual((self.root.parent / 'web.update-backup/old.txt').read_text(), 'previous installation')
        self.assertEqual(untouched.read_text(), 'preserve')
        with self.assertRaisesRegex(ValueError, '已经'):
            self.update.install_app(prepared['id'])

    def test_failed_directory_replace_rolls_back(self):
        prepared = self.prepare()
        original = updater.os.replace
        calls = []
        def replace(source, target):
            calls.append((source, target))
            if len(calls) == 2:
                raise OSError('simulated locked file')
            return original(source, target)
        with patch.object(updater.os, 'replace', replace), self.assertRaises(OSError):
            self.update.install_app(prepared['id'])
        self.assertEqual(self.update.local_version(), '0.1.0-alpha.16')
        self.assertTrue((self.root / 'old.txt').is_file())
        self.assertEqual(list(self.root.parent.glob('.ds5-update-*')), [])

    def test_app_update_reloads_handlers_and_keeps_the_same_listening_port(self):
        # Install the real Python backend into an isolated temporary app,
        # then perform the HTTP apply -> reload -> health-check sequence.
        for name in tuple(self.files):
            if name.endswith('.py'):
                self.files[name] = (ROOT / name).read_bytes()
        name = 'ds5dongle-local-config-v0.1.0-alpha.17.zip'
        self.packages[name] = archive(self.files)
        self.refresh_checksums()
        prepared = self.prepare()
        server, url = server_module.select_server(self.root, [0])
        server.updater = self.update
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            request = Request(url + '/api/updates/apply', data=json.dumps({'id': prepared['id']}).encode(),
                              headers={'X-DS5-Update-Token': self.update.token, 'Content-Type': 'application/json'})
            with urlopen(request) as response:
                self.assertTrue(json.load(response)['restart'])
            thread.join(5)
            self.assertFalse(thread.is_alive())
            server_module.reload_server(server, self.root)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            with urlopen(url + '/api/updates/state') as response:
                state = json.load(response)
            self.assertEqual(state['runtime_version'], '0.1.0-alpha.17')
            self.assertEqual(state['version'], '0.1.0-alpha.17')
            self.assertNotEqual(state['token'], self.update.token)
        finally:
            if thread.is_alive():
                server.shutdown()
            server.server_close()
            thread.join()
            sys.modules['updater'] = updater

    def test_local_api_requires_host_origin_and_session_token(self):
        server, url = server_module.select_server(self.root, [0])
        server.updater = self.update
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with urlopen(url + '/api/updates/state') as response:
                state = json.load(response)
            self.assertEqual(state['version'], '0.1.0-alpha.16')
            for headers in ({}, {'X-DS5-Update-Token': state['token'], 'Origin': 'https://evil.example'},
                            {'X-DS5-Update-Token': state['token'], 'Host': 'evil.example'}):
                with self.assertRaises(HTTPError) as error:
                    urlopen(Request(url + '/api/updates/check', headers=headers))
                self.assertEqual(error.exception.code, 403)
            request = Request(url + '/api/updates/check', headers={'X-DS5-Update-Token': state['token']})
            with urlopen(request) as response:
                self.assertTrue(json.load(response)['app_update'])
        finally:
            server.shutdown()
            server.server_close()
            thread.join()


if __name__ == '__main__':
    unittest.main()
