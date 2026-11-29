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
API_RELEASES = API.removesuffix('/latest')
MAX_DOWNLOAD = 24 * 1024 * 1024


def version_key(value):
    match = re.fullmatch(r'v?(\d+)\.(\d+)\.(\d+)(?:-alpha\.(\d+))?', value)
    if not match:
        raise ValueError('不支持的版本号')
    major, minor, patch, alpha = match.groups()
    return tuple(map(int, (major, minor, patch))) + (int(alpha) if alpha else 1000000000,)


def download(url, limit=MAX_DOWNLOAD):
    accept = 'application/vnd.github+json' if url.startswith('https://api.github.com/') else '*/*'
    request = urllib.request.Request(url, headers={'User-Agent': 'DS5-Link-Updater/1', 'Accept': accept, 'Cache-Control': 'no-cache'})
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


def release_from_page(fetch, selected_tag=None):
    """GitHub's unauthenticated API has a shared IP rate limit. Its official
    release page plus checksum asset provide a no-token fallback."""
    page = ReleasePage()
    page.feed(fetch(RELEASES + ('/tag/' + selected_tag if selected_tag else '/latest'), 4 * 1024 * 1024).decode('utf-8'))
    canonical = urljoin('https://github.com', page.metadata.get('og:url', ''))
    prefix = RELEASES + '/tag/'
    if not canonical.startswith(prefix):
        raise ValueError('无法从 GitHub 发布页面识别版本')
    tag = canonical[len(prefix):]
    version_key(tag)
    if selected_tag and tag != selected_tag:
        raise ValueError('发布页面与所选版本不一致')
    checksum = fetch(RELEASES + '/download/' + tag + '/SHA256SUMS.txt', 16384).decode('ascii')
    names = set()
    for line in checksum.splitlines():
        parts = line.split()
        if len(parts) == 2 and re.fullmatch('[0-9a-f]{64}', parts[0]):
            names.add(parts[1])
    return {'tag_name': tag, 'name': page.metadata.get('og:title', ''),
            'body': ''.join(page.text).strip() or '完整更新说明见发布页面。',
            'assets': [{'name': name} for name in names | {'SHA256SUMS.txt'}]}


class ReleaseLinks(HTMLParser):
    def __init__(self):
        super().__init__()
        self.tags = {}
        self.current = None
        self.text = []

    def handle_starttag(self, tag, attrs):
        if tag != 'a':
            return
        href = urljoin('https://github.com', dict(attrs).get('href', ''))
        prefix = RELEASES + '/tag/'
        if href.startswith(prefix):
            candidate = href[len(prefix):]
            try:
                version_key(candidate)
            except ValueError:
                return
            self.current = candidate
            self.text = []

    def handle_data(self, data):
        if self.current:
            self.text.append(data)

    def handle_endtag(self, tag):
        if tag == 'a' and self.current:
            title = ' '.join(''.join(self.text).split())
            if len(title) >= len(self.tags.get(self.current, '')):
                self.tags[self.current] = title
            self.current = None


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
        self.version_list = None
        self.list_checked = 0
        self.release_cache = {}

    def local_version(self):
        return json.loads((self.root / 'version.json').read_text(encoding='utf-8'))['version']

    def describe(self, release):
        tag = release.get('tag_name', '')
        version_key(tag)
        if release.get('draft'):
            raise ValueError('该版本尚未公开发布')
        names = {item['name'] for item in release.get('assets', [])}
        wanted = {f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip', f'ds5dongle-local-config-{tag}.zip', 'SHA256SUMS.txt'}
        if not wanted <= names:
            raise ValueError('该 Release 的更新附件不完整')
        return {'tag': tag, 'version': tag.removeprefix('v'),
                'revision': (re.search(r'\br\d+\b', release.get('name', '')) or [''])[0],
                'notes': str(release.get('body', ''))[:32000], 'prerelease': bool(release.get('prerelease')),
                'url': f'{RELEASES}/tag/{tag}'}

    def with_local(self, release):
        return {**release, 'current': self.local_version(),
                'app_update': version_key(release['version']) > version_key(self.local_version())}

    def versions(self, refresh=False):
        with self.lock:
            if self.version_list is None or refresh or time.monotonic() - self.list_checked > 600:
                try:
                    releases = json.loads(self.fetch(API_RELEASES + '?per_page=100', 4 * 1024 * 1024))
                    if not isinstance(releases, list):
                        raise ValueError('版本列表格式无效')
                except urllib.error.HTTPError as error:
                    if error.code not in (403, 429):
                        raise
                    links = ReleaseLinks()
                    # Two official list pages cover up to twenty historical
                    # Releases without using the rate-limited public API.
                    for suffix in ('', '?page=2'):
                        links.feed(self.fetch(RELEASES + suffix, 4 * 1024 * 1024).decode('utf-8'))
                    releases = [{'tag_name': tag, 'name': title} for tag, title in links.tags.items()]
                entries = {}
                for release in releases:
                    if release.get('draft'):
                        continue
                    tag = release.get('tag_name', '')
                    try:
                        version_key(tag)
                    except ValueError:
                        continue
                    names = {item['name'] for item in release.get('assets', [])}
                    wanted = {f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip', f'ds5dongle-local-config-{tag}.zip', 'SHA256SUMS.txt'}
                    entries[tag] = {'tag': tag, 'title': release.get('name') or tag,
                                    'prerelease': bool(release.get('prerelease')),
                                    'available': wanted <= names if 'assets' in release else True}
                self.version_list = sorted(entries.values(), key=lambda item: version_key(item['tag']), reverse=True)
                self.list_checked = time.monotonic()
            return {'versions': self.version_list}

    def release_info(self, tag):
        version_key(tag)  # Validate before constructing any request URL.
        with self.lock:
            if self.cached and self.cached['tag'] == tag and time.monotonic() - self.checked <= 600:
                return self.with_local(self.cached)
            cached = self.release_cache.get(tag)
            if cached and time.monotonic() - cached[0] <= 600:
                return self.with_local(cached[1])
            try:
                release = json.loads(self.fetch(API_RELEASES + '/tags/' + tag, 1024 * 1024))
            except urllib.error.HTTPError as error:
                if error.code not in (403, 429):
                    raise
                release = release_from_page(self.fetch, tag)
            if release.get('tag_name') != tag:
                raise ValueError('发布信息与所选版本不一致')
            result = self.describe(release)
            self.release_cache[tag] = (time.monotonic(), result)
            return self.with_local(result)

    def check(self, refresh=False):
        with self.lock:
            if not self.cached or refresh or time.monotonic() - self.checked > 600:
                try:
                    release = json.loads(self.fetch(API, 1024 * 1024))
                except urllib.error.HTTPError as error:
                    if error.code not in (403, 429):
                        raise
                    release = release_from_page(self.fetch)
                if release.get('draft') or release.get('prerelease'):
                    raise ValueError('未找到正式发布的更新')
                self.cached = self.describe(release)
                self.checked = time.monotonic()
            return self.with_local(self.cached)

    def prepare(self, tag):
        release = self.release_info(tag)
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
            build = fw.get('firmware_build', '')
            if build and not re.fullmatch(r'u1-a\d+', build):
                raise ValueError('不支持的固件回补标识')
            marker = revision + (' ' + build if build else '')
            if not re.search(rb'LCT616-DS5 \d+\.\d+ Pro-dev1 ' + marker.encode('ascii') + rb'\x00', image):
                raise ValueError('镜像内的板型或版本标识不匹配')
            # Older Releases can be downloaded for the initial manual upgrade;
            # automatic flashing accepts only protocol-aware release packages.
            protocol = fw.get('update_protocol', 0)
            if protocol not in (0, 1):
                raise ValueError('不支持该版本的镜像更新协议')
            tool_version = manifests['app'].get('tool_version', tag.removeprefix('v'))
            version_key(tool_version)
            if protocol == 1:
                app_version = json.loads(contents['app'].get('web/version.json', b'{}'))
                if app_version.get('version') != tool_version or app_version.get('update_protocol') != 1:
                    raise ValueError('配置工具更新协议不匹配')
            prepared = {'id': secrets.token_urlsafe(20), 'tag': tag, 'revision': revision,
                        'size': len(image), 'crc32': zlib.crc32(image),
                        'sha256': hashlib.sha256(image).hexdigest(), 'update_protocol': protocol,
                        'transfer_protocol': 1,
                        'firmware_build': build, 'tool_version': tool_version,
                        'app_update': version_key(tool_version) > version_key(self.local_version()),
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
            tool_version = update.get('tool_version', update['tag'].removeprefix('v'))
            if version_key(tool_version) <= version_key(self.local_version()):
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
                return 'v' + tool_version
            finally:
                if stage.exists():
                    shutil.rmtree(stage)
