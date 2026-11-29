"""Release discovery and verified downloads for the localhost configuration UI."""
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import secrets
import shutil
import stat
import tempfile
import threading
import time
import urllib.request
import urllib.error
from urllib.parse import urljoin
from html.parser import HTMLParser
import zipfile
import zlib

REPO = 'infinitytom/ds5dongle-switch-pro'
RELEASES = f'https://github.com/{REPO}/releases'
API = f'https://api.github.com/repos/{REPO}/releases/latest'
MAX_DOWNLOAD = 24 * 1024 * 1024


def version_key(value):
    match = re.fullmatch(r'v?(\d+)\.(\d+)\.(\d+)(?:-alpha\.(\d+))?', value)
    if not match:
        raise ValueError('不支持的版本号')
    major, minor, patch, alpha = match.groups()
    return tuple(map(int, (major, minor, patch))) + (int(alpha) if alpha else 1000000000,)


def download(url, limit=MAX_DOWNLOAD):
    request = urllib.request.Request(url, headers={'User-Agent': 'DS5-Link-Updater/1', 'Accept': 'application/vnd.github+json'})
    with urllib.request.urlopen(request, timeout=30) as response:
        data = response.read(limit + 1)
    if len(data) > limit:
        raise ValueError('更新文件超过大小限制')
    return data


class ReleasePage(HTMLParser):
    def __init__(self):
        super().__init__()
        self.metadata = {}
        self.depth = 0
        self.text = []

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag == 'meta' and attrs.get('property') in ('og:url', 'og:title'):
            self.metadata[attrs['property']] = attrs.get('content', '')
        if self.depth and tag not in ('br', 'hr', 'img', 'input', 'meta', 'link', 'wbr', 'source'):
            self.depth += 1
        elif attrs.get('data-test-selector') == 'body-content':
            self.depth = 1
        if self.depth and tag in ('p', 'li', 'h1', 'h2', 'h3', 'br'):
            self.text.append('\n')

    def handle_endtag(self, tag):
        if self.depth:
            self.depth -= 1

    def handle_data(self, data):
        if self.depth:
            self.text.append(data)


def release_from_page(fetch):
    """GitHub's unauthenticated API has a shared IP rate limit. Its official
    release page plus checksum asset provide a no-token fallback."""
    page = ReleasePage()
    page.feed(fetch(RELEASES + '/latest', 4 * 1024 * 1024).decode('utf-8'))
    canonical = urljoin('https://github.com', page.metadata.get('og:url', ''))
    prefix = RELEASES + '/tag/'
    if not canonical.startswith(prefix):
        raise ValueError('无法从 GitHub 发布页面识别版本')
    tag = canonical[len(prefix):]
    version_key(tag)
    checksum = fetch(RELEASES + '/download/' + tag + '/SHA256SUMS.txt', 16384).decode('ascii')
    names = set()
    for line in checksum.splitlines():
        parts = line.split()
        if len(parts) == 2 and re.fullmatch('[0-9a-f]{64}', parts[0]):
            names.add(parts[1])
    return {'tag_name': tag, 'name': page.metadata.get('og:title', ''),
            'body': ''.join(page.text).strip() or '完整更新说明见发布页面。',
            'assets': [{'name': name} for name in names | {'SHA256SUMS.txt'}]}


def read_archive(data):
    result = {}
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        if sum(item.file_size for item in archive.infolist()) > MAX_DOWNLOAD:
            raise ValueError('更新包解压大小异常')
        for item in archive.infolist():
            name = item.filename
            path = PurePosixPath(name)
            if (not name or '\\' in name or ':' in name or path.is_absolute() or '..' in path.parts
                    or name != path.as_posix() or name in result or stat.S_ISLNK(item.external_attr >> 16)):
                raise ValueError('更新包包含无效路径')
            if not item.is_dir():
                result[name] = archive.read(item)
    manifest = json.loads(result.get('manifest.json', b'{}'))
    files = manifest.get('files')
    if not isinstance(files, dict) or set(files) != set(result) - {'manifest.json'}:
        raise ValueError('更新包清单不完整')
    for name, entry in files.items():
        if entry.get('bytes') != len(result[name]) or entry.get('sha256') != hashlib.sha256(result[name]).hexdigest():
            raise ValueError('更新包内部校验失败')
    return result, manifest


class Updater:
    def __init__(self, root, fetch=download):
        self.root = Path(root).resolve()  # web directory
        self.fetch = fetch
        self.token = secrets.token_urlsafe(32)
        self.lock = threading.Lock()
        self.cached = None
        self.checked = 0
        self.prepared = None
        self.runtime_version = self.local_version() if (self.root / 'version.json').is_file() else 'unknown'

    def local_version(self):
        return json.loads((self.root / 'version.json').read_text(encoding='utf-8'))['version']

    def check(self, refresh=False):
        with self.lock:
            if not self.cached or refresh or time.monotonic() - self.checked > 600:
                try:
                    release = json.loads(self.fetch(API, 1024 * 1024))
                except urllib.error.HTTPError as error:
                    if error.code not in (403, 429):
                        raise
                    release = release_from_page(self.fetch)
                tag = release.get('tag_name', '')
                version_key(tag)
                if release.get('draft') or release.get('prerelease'):
                    raise ValueError('未找到正式发布的更新')
                names = {item['name'] for item in release.get('assets', [])}
                wanted = {f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip', f'ds5dongle-local-config-{tag}.zip', 'SHA256SUMS.txt'}
                if not wanted <= names:
                    raise ValueError('该 Release 的更新附件不完整')
                self.cached = {'tag': tag, 'version': tag.removeprefix('v'),
                               'revision': (re.search(r'\br\d+\b', release.get('name', '')) or [''])[0],
                               'notes': str(release.get('body', ''))[:32000],
                               'url': f'{RELEASES}/tag/{tag}'}
                self.checked = time.monotonic()
            return {**self.cached, 'current': self.local_version(),
                    'app_update': version_key(self.cached['version']) > version_key(self.local_version())}

    def prepare(self, tag):
        release = self.check()
        if release['tag'] != tag:
            raise ValueError('发布版本已变化，请重新检查')
        with self.lock:
            base = f'{RELEASES}/download/{tag}/'
            checksum_bytes = self.fetch(base + 'SHA256SUMS.txt', 16384)
            checksums = {}
            for line in checksum_bytes.decode('ascii').splitlines():
                parts = line.split()
                if len(parts) != 2 or not re.fullmatch('[0-9a-f]{64}', parts[0]) or parts[1] in checksums:
                    raise ValueError('校验清单格式无效')
                checksums[parts[1]] = parts[0]
            packages = {}
            manifests = {}
            contents = {}
            for kind, name in [('firmware', f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip'),
                               ('app', f'ds5dongle-local-config-{tag}.zip')]:
                data = self.fetch(base + name, MAX_DOWNLOAD)
                if hashlib.sha256(data).hexdigest() != checksums.get(name):
                    raise ValueError('下载校验失败，请重试')
                files, manifest = read_archive(data)
                if manifest.get('version') != tag or manifest.get('local_preview') or manifest.get('uncommitted_source_snapshot'):
                    raise ValueError('下载的版本不是完整发布版本')
                packages[kind] = (name, data)
                contents[kind], manifests[kind] = files, manifest
            fw = manifests['firmware']
            if fw.get('board') != 'lctech616' or fw.get('usb_speed') != 'fs':
                raise ValueError('固件不适用于 LCTech BL616 Full-Speed')
            image = contents['firmware'].get('ds5dongle-lctech616.bin', b'')
            if not (4096 <= len(image) <= 0x168000) or image[:4] != b'BFNP' or image[8:12] != b'FCFG':
                raise ValueError('固件镜像格式无效')
            revision = fw.get('firmware_revision', '')
            if not re.fullmatch(r'r\d+', revision) or manifests['app'].get('firmware_revision') != revision:
                raise ValueError('固件与配置工具版本不匹配')
            if not re.search(rb'LCT616-DS5 \d+\.\d+ Pro-dev1 ' + revision.encode('ascii') + rb'\x00', image):
                raise ValueError('镜像内的板型或版本标识不匹配')
            # Older Releases can be downloaded for the initial manual upgrade;
            # automatic flashing accepts only protocol-aware release packages.
            protocol = fw.get('update_protocol', 0)
            if protocol == 1:
                app_version = json.loads(contents['app'].get('web/version.json', b'{}'))
                if app_version.get('version') != tag.removeprefix('v') or app_version.get('update_protocol') != 1:
                    raise ValueError('配置工具更新协议不匹配')
            prepared = {'id': secrets.token_urlsafe(20), 'tag': tag, 'revision': revision,
                        'size': len(image), 'crc32': zlib.crc32(image),
                        'sha256': hashlib.sha256(image).hexdigest(), 'update_protocol': protocol,
                        'image': image, 'contents': contents, 'packages': packages, 'at': time.monotonic()}
            self.prepared = prepared
            return {key: value for key, value in prepared.items()
                    if key not in ('image', 'contents', 'packages', 'at')}

    def prepared_update(self, update_id):
        if not self.prepared or self.prepared['id'] != update_id or time.monotonic() - self.prepared['at'] > 3600:
            raise ValueError('更新准备已过期，请重新检查')
        return self.prepared

    def install_app(self, update_id):
        with self.lock:
            update = self.prepared_update(update_id)
            if version_key(update['tag']) <= version_key(self.local_version()):
                raise ValueError('配置工具已经是此版本或更新版本')
            if update['update_protocol'] != 1:
                raise ValueError('该版本尚不支持配置工具自动安装')
            files = update['contents']['app']
            required = {'web/serve.py', 'web/updater.py', 'web/dashboard.js', 'web/dashboard.css',
                        'web/config.js', 'web/index.html', 'web/version.json', 'web/updates.js'}
            if not required <= files.keys():
                raise ValueError('配置工具文件不完整')
            # Replace one directory on the same volume. Keep the previous web
            # directory as a rollback copy; no arbitrary archive extraction.
            backup = self.root.with_name('web.update-backup')
            stage = Path(tempfile.mkdtemp(prefix='.ds5-update-', dir=self.root.parent))
            try:
                for name, data in files.items():
                    if not name.startswith('web/'):
                        continue
                    target = stage / PurePosixPath(name).relative_to('web')
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(data)
                if backup.exists():
                    shutil.rmtree(backup)
                os.replace(self.root, backup)
                try:
                    os.replace(stage, self.root)
                except OSError:
                    os.replace(backup, self.root)
                    raise
                # These launchers are version-stable: the running launcher
                # continues to invoke web/serve.py at the same path.
                return update['tag']
            finally:
                if stage.exists():
                    shutil.rmtree(stage)
