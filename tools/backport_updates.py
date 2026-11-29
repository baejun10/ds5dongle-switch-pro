"""Backport only USB updates to historical releases; never flashes hardware.

prepare: isolated historical worktrees, source commits and BL616 FS builds.
package: verified release ZIPs with current tool and exact firmware sources.
Publishing is deliberately a separate, explicit gh operation.
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build-tests/backports'
INDEX = OUT / 'index.json'
TAGS = [f'v0.1.0-alpha.{number}' for number in (1, 2, 3, 4, 8, 9, 10, 12, 13, 14, 15)]


def backup():
    def one(tag):
        folder=OUT / ('original-' + tag)
        folder.mkdir(parents=True,exist_ok=True)
        metadata=folder / 'release.json'
        if not metadata.exists():
            metadata.write_text(run('gh','release','view',tag,'--repo','infinitytom/ds5dongle-switch-pro',
                                    '--json','tagName,body,assets,isPrerelease,publishedAt'),encoding='utf-8')
        for name in (f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip',f'ds5dongle-local-config-{tag}.zip','SHA256SUMS.txt'):
            if not (folder/name).exists():
                run('gh','release','download',tag,'--repo','infinitytom/ds5dongle-switch-pro','--pattern',name,'--dir',str(folder))
        for line in (folder/'SHA256SUMS.txt').read_text().splitlines():
            digest,name=line.split()
            if (folder/name).exists():
                assert hashlib.sha256((folder/name).read_bytes()).hexdigest()==digest,tag
        target=OUT / f'ds5dongle-original-assets-{tag}-before-u1.zip'
        with zipfile.ZipFile(target,'w',zipfile.ZIP_DEFLATED) as archive:
            for path in sorted(folder.iterdir()):
                if path.is_file():archive.write(path,path.name)
        return tag
    OUT.mkdir(parents=True,exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        for tag in pool.map(one,TAGS+['v0.1.0-alpha.16']):
            print(tag,'original assets backed up',flush=True)


def run(*args, cwd=ROOT, **kwargs):
    return subprocess.check_output(args, cwd=cwd, text=True, encoding='utf-8', errors='replace', **kwargs).strip()


def prepare():
    OUT.mkdir(parents=True, exist_ok=True)
    records = json.loads(INDEX.read_text()) if INDEX.exists() else {}
    for tag in TAGS:
        number = tag.rsplit('.', 1)[1]
        tree = OUT / ('alpha' + number)
        branch = 'codex/usb-update-backport-alpha' + number
        if tag not in records:
            if not tree.exists():
                run('git', 'worktree', 'add', '-b', branch, str(tree), tag)
            source = tree / 'src/usb_gamepad.c'
            text = source.read_text(encoding='utf-8')
            if 'firmware_update.h' not in text:
                revision = (re.search(r'Pro-dev1 (r\d+)', text) or [None, 'r0'])[1]
                build = 'u1-a' + number
                text = '#include "firmware_update.h"\n' + text
                anchor = 'void usb_gamepad_process_deferred(void)\n{'
                assert text.count(anchor) == 1, tag
                reboot = ('static void update_reboot(void)\n{\n'
                          '    vTaskDelay(pdMS_TO_TICKS(100));\n'
                          '    usb_soft_disconnect();\n'
                          '    vTaskDelay(pdMS_TO_TICKS(300));\n'
                          '    GLB_SW_System_Reset();\n}\n\n')
                text = text.replace(anchor, reboot + 'ATTR_TCM_SECTION\n' + anchor + '\n    if(firmware_update_process()) { update_reboot();return; }\n    if(firmware_update_busy())return;')
                text, count = re.subn(r'" Pro-dev1(?: r\d+)?"', '" Pro-dev1 ' + revision + ' ' + build + '"', text)
                assert count == 2, (tag, count)
                text, count = re.subn(r'feature_resp_buf\[3\]\s*=\s*0;.*?feature_resp_buf\[11\]\s*=\s*0;',
                                     'firmware_update_status(feature_resp_buf+3);', text, flags=re.S)
                assert count == 1, (tag, count)
                text = text.replace('uint8_t aflags = 0x80;', 'uint8_t aflags = 0x80;\n            if(firmware_update_supported())aflags|=0x40;')
                if 'feature_resp_buf[52]' in text:
                    text = re.sub(r'(feature_resp_buf\[52\]\s*=[^;]+;)', r'\1\n            if(firmware_update_supported())feature_resp_buf[52]|=128;', text)
                anchor = '        uint8_t cmd = payload[0];'
                assert anchor in text, tag
                text = text.replace(anchor, anchor + '\n        if(cmd>=0x20 && cmd<=0x24) { firmware_update_submit(payload,payload_len);return; }\n        if(firmware_update_busy())return;', 1)
                text = text.replace('    /* Button remap command', '    if(firmware_update_busy())return;\n    /* Button remap command', 1)
                source.write_text(text, encoding='utf-8')
                cmake = tree / 'CMakeLists.txt'
                value = cmake.read_text(encoding='utf-8').replace('    src/remap.c', '    src/firmware_update.c\n    src/firmware_update_port.c\n    src/remap.c')
                assert 'src/firmware_update_port.c' in value
                cmake.write_text(value, encoding='utf-8')
                for name in ('firmware_update.h', 'firmware_update.c', 'firmware_update_port.c'):
                    shutil.copyfile(ROOT / 'src' / name, tree / 'src' / name)
                shutil.copyfile(ROOT / 'build_windows.bat', tree / 'build_windows.bat')
                (tree / 'tools/python-shim').mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / 'tools/python-shim/python3.cmd', tree / 'tools/python-shim/python3.cmd')
                (tree / 'BACKPORT_UPDATE.md').write_text(
                    f'# {tag}: USB update backport {build}\n\n'
                    f'Original firmware base: {tag}. Runtime revision: {revision} {build}.\n'
                    'Only the USB update module, task hook, status/capability bits, build label and Windows build support are backported.\n'
                    'Original controller modes and game behavior remain from this historical source.\n'
                    'Update engine source: 14f55bb2dd053d1fcf48229e16116983c5065511.\n'
                    'The new local configuration tool is packaged separately with its own source commit.\n'
                    'Not hardware verified. First installation from an original pre-r16 image requires manual flashing.\n', encoding='utf-8')
                run('git', 'add', 'src/usb_gamepad.c', 'src/firmware_update.h', 'src/firmware_update.c', 'src/firmware_update_port.c',
                    'CMakeLists.txt', 'build_windows.bat', 'tools/python-shim/python3.cmd', 'BACKPORT_UPDATE.md', cwd=tree)
                run('git', 'commit', '-m', f'Backport USB firmware updates to {tag} ({build})', cwd=tree)
            else:
                revision = re.search(r'Pro-dev1 (r\d+)', text)[1]
                build = 'u1-a' + number
            records[tag] = {'tree': str(tree), 'branch': branch, 'revision': revision, 'build': build,
                            'source_commit': run('git', 'rev-parse', 'HEAD', cwd=tree)}
            INDEX.write_text(json.dumps(records, indent=2), encoding='utf-8')
        record = records[tag]
        image = tree / 'firmware/lctech616/ds5dongle-lctech616.bin'
        if not record.get('built'):
            print('Building', tag, flush=True)
            env = dict(os.environ, BL_SDK_BASE=str(ROOT.parent / 'bouffalo_sdk'),
                       TOOLCHAIN_PATH=str(ROOT.parent / 'toolchain_gcc_t-head_windows'),
                       BOARD_TYPE='lctech616', USB_SPEED='fs', NUMBER_OF_PROCESSORS='16')
            log = OUT / ('alpha' + number + '-build.log')
            with log.open('wb') as target:
                result = subprocess.run(['cmd', '/c', str(tree / 'build_windows.bat'), 'build'], cwd=tree,
                                        env=env, stdout=target, stderr=subprocess.STDOUT)
            if result.returncode:
                raise SystemExit(f'{tag} failed; inspect {log}')
            data = image.read_bytes()
            assert (' Pro-dev1 ' + record['revision'] + ' ' + record['build']).encode() + b'\0' in data
            preprocessed = (tree / 'build/CMakeFiles/app.dir/src/firmware_update_port.c.i').read_text(errors='replace')
            supported = preprocessed[preprocessed.rfind('firmware_update_supported(void)'):]
            assert re.search(r'return\s+(?:#.*?\n)*\s*1', supported), 'OTA capability must be enabled'
            record.update(built=True, bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
            INDEX.write_text(json.dumps(records, indent=2), encoding='utf-8')
        print(tag, record['revision'], record['build'], record['bytes'], 'ready', flush=True)


def repair():
    """Preserve the historical task's original TCM placement after inserting
    the reboot helper; rebuild independently in isolated project directories."""
    records=json.loads(INDEX.read_text())
    pending=[]
    for tag,record in records.items():
        tree=Path(record['tree']);source=tree/'src/usb_gamepad.c'
        text=source.read_text(encoding='utf-8')
        anchor='\nvoid usb_gamepad_process_deferred(void)'
        if '\nATTR_TCM_SECTION'+anchor not in text:
            text=text.replace(anchor,'\nATTR_TCM_SECTION'+anchor,1)
            source.write_text(text,encoding='utf-8')
            run('git','add','src/usb_gamepad.c',cwd=tree)
            run('git','commit','-m','Preserve original USB task TCM placement in update backport',cwd=tree)
            record['source_commit']=run('git','rev-parse','HEAD',cwd=tree)
            record['built']=False
        if not record.get('built'):pending.append((tag,record))
    INDEX.write_text(json.dumps(records,indent=2),encoding='utf-8')
    def build(item):
        tag,record=item;tree=Path(record['tree'])
        env=dict(os.environ,BL_SDK_BASE=str(ROOT.parent/'bouffalo_sdk'),TOOLCHAIN_PATH=str(ROOT.parent/'toolchain_gcc_t-head_windows'),BOARD_TYPE='lctech616',USB_SPEED='fs',NUMBER_OF_PROCESSORS='8')
        log=OUT/(tag+'-final-build.log')
        with log.open('wb') as target:
            result=subprocess.run(['cmd','/c',str(tree/'build_windows.bat'),'build'],cwd=tree,env=env,stdout=target,stderr=subprocess.STDOUT)
        if result.returncode:raise RuntimeError(str(log))
        image=(tree/'firmware/lctech616/ds5dongle-lctech616.bin').read_bytes()
        assert (' Pro-dev1 '+record['revision']+' '+record['build']).encode()+b'\0' in image
        return tag,len(image),hashlib.sha256(image).hexdigest()
    with ThreadPoolExecutor(max_workers=3) as pool:
        futures=[pool.submit(build,item) for item in pending]
        for future in as_completed(futures):
            tag,size,digest=future.result();records[tag].update(built=True,bytes=size,sha256=digest)
            INDEX.write_text(json.dumps(records,indent=2),encoding='utf-8')
            print(tag,'final source and build verified',flush=True)


def validate():
    import sys
    sys.path.insert(0,str(ROOT/'web'))
    from updater import Updater, API_RELEASES, RELEASES
    tags=TAGS+['v0.1.0-alpha.16']
    for tag in tags:
        folder=OUT/('packages-'+tag)
        def fetch(url,limit):
            if url==API_RELEASES+'/tags/'+tag:
                return json.dumps({'tag_name':tag,'name':tag,'assets':[{'name':path.name} for path in folder.iterdir()]}).encode()
            assert url.startswith(RELEASES+'/download/'+tag+'/'),url
            return (folder/url.rsplit('/',1)[1]).read_bytes()
        u=Updater(ROOT/'web',fetch);prepared=u.prepare(tag)
        assert prepared['update_protocol']==1 and prepared['transfer_protocol']==1
        assert prepared['tool_version']==json.loads((ROOT/'web/version.json').read_text())['version']
        assert tag.endswith('.16') or prepared['firmware_build'].startswith('u1-a')
        print(tag,'package and update compatibility verified',flush=True)


def publish():
    records=json.loads(INDEX.read_text())
    branches=[record['branch'] for record in records.values()]
    print(run('git','push','--atomic','origin',*branches),flush=True)
    report=[]
    for tag in TAGS+['v0.1.0-alpha.16']:
        folder=OUT/('packages-'+tag)
        original=OUT/f'ds5dongle-original-assets-{tag}-before-u1.zip'
        assert original.is_file()
        run('gh','release','upload',tag,str(original),'--repo','infinitytom/ds5dongle-switch-pro','--clobber')
        paths=[folder/f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip',folder/f'ds5dongle-local-config-{tag}.zip',folder/'SHA256SUMS.txt']
        run('gh','release','upload',tag,*map(str,paths),'--repo','infinitytom/ds5dongle-switch-pro','--clobber')
        metadata=json.loads((OUT/('original-'+tag)/'release.json').read_text(encoding='utf-8'))
        if tag in records:
            record=records[tag]
            note=f'固件已回补 USB 升级，保留原版本功能，版本标识为 **{record["revision"]} {record["build"]}**。源码：[回补提交](https://github.com/infinitytom/ds5dongle-switch-pro/tree/{record["source_commit"]})，包内亦有 source-snapshot.zip。'
        else:
            note='原 r16 固件保持不变，已经支持 USB 升级；仅刷新配套配置工具。'
        body=(f'## 2026-11-29 更新附件：USB 升级兼容回补\n\n{note}\n\n'
              '配套配置工具已更新到 **alpha.17**，可选择历史版本、重刷和回退；工具版本与所选固件独立。'
              '已刷入设备的原始旧固件不会自动获得此能力，首次需手动重刷支持升级的固件。'
              '附件已重新生成校验值，原始 Git 标签不改动。\n\n'
              f'原始发布附件备份：`{original.name}`。回补编译和软件校验通过，真实 Flash 写入、启动与断电恢复仍待硬件验证。\n\n'
              '---\n\n## 以下为原始发布说明（历史记录）\n\n'+metadata['body'])
        note_file=folder/'release-notes.md';note_file.write_text(body,encoding='utf-8')
        run('gh','release','edit',tag,'--repo','infinitytom/ds5dongle-switch-pro','--notes-file',str(note_file))
        current=json.loads(run('gh','release','view',tag,'--repo','infinitytom/ds5dongle-switch-pro','--json','assets'))
        remote={item['name']:item.get('digest','') for item in current['assets']}
        for path in paths+[original]:
            assert remote[path.name]=='sha256:'+hashlib.sha256(path.read_bytes()).hexdigest(),(tag,path.name)
        report.append({'tag':tag,'verified':True,'files':remote})
        (OUT/'published.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
        print(tag,'published and remote hashes verified',flush=True)


def pack_zip(path, files, manifest):
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as target:
        for name, data in files.items():
            target.writestr(name, data)
        target.writestr('manifest.json', json.dumps({**manifest, 'files': {
            name: {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()} for name, data in files.items()
        }}, ensure_ascii=False, indent=2))


def package():
    records = json.loads(INDEX.read_text())
    tag16='v0.1.0-alpha.16'
    tree16=OUT/'alpha16-original'
    (tree16/'firmware/lctech616').mkdir(parents=True,exist_ok=True)
    original16=OUT/('original-'+tag16)/f'ds5dongle-switch-pro-lctech616-fs-{tag16}.zip'
    with zipfile.ZipFile(original16) as source:
        info=json.loads(source.read('manifest.json'))
        for name in ('LICENSE','NOTICE'):
            (tree16/name).write_bytes(source.read(name))
        for name in ('ds5dongle-lctech616.bin','boot2_bl616_isp_release_v8.1.8.bin','partition.bin','partition_cfg_4M_nosec.toml','flash_prog_cfg.ini'):
            (tree16/'firmware/lctech616'/name).write_bytes(source.read(name))
    (tree16/'BACKPORT_UPDATE.md').write_text('# alpha.16\n\nOriginal r16 firmware is unchanged and already supports USB updates. The configuration tool has been refreshed.\n',encoding='utf-8')
    records[tag16]={'tree':str(tree16),'built':True,'revision':'r16','build':'','source_commit':info['source_commit']}
    tool_version = json.loads((ROOT / 'web/version.json').read_text())['version']
    tool_commit = run('git', 'rev-parse', 'HEAD')
    if run('git', 'status', '--porcelain'):
        raise SystemExit('Commit the tool before packaging historical releases.')
    for tag, record in records.items():
        assert record['built'], tag
        tree = Path(record['tree'])
        folder = OUT / ('packages-' + tag)
        folder.mkdir(exist_ok=True)
        source = subprocess.check_output(['git', 'archive', '--format=zip', record['source_commit']], cwd=ROOT)
        common = {name: (tree / name).read_bytes() for name in ('LICENSE', 'NOTICE')}
        if (tree/'lib/PicoSwitch2-APACHE-2.0.txt').is_file():
            common['PicoSwitch2-APACHE-2.0.txt']=(tree/'lib/PicoSwitch2-APACHE-2.0.txt').read_bytes()
        source_note = (f'Firmware original release: {tag}\nBackport firmware source: https://github.com/infinitytom/ds5dongle-switch-pro/tree/{record["source_commit"]}\n'
                       f'Configuration tool source: https://github.com/infinitytom/ds5dongle-switch-pro/tree/{tool_commit}\n'
                       f'Configuration tool version: {tool_version}\nExact firmware sources: source-snapshot.zip\n'
                       'SDK source: https://github.com/sqlCRT/bouffalo_sdk/tree/b3532953322194233f80436701e7fb6bb4ad8275\n'
                       'Historical Git tags retain original sources. These assets are explicitly labeled u1 backports.\n')
        common['SOURCE.txt'] = source_note.encode()
        common['UPDATES_CN.md'] = (ROOT / 'docs/UPDATES_CN.md').read_bytes()
        common['BACKPORT_UPDATE.md'] = (tree / 'BACKPORT_UPDATE.md').read_bytes()
        common['source-snapshot.zip'] = source
        manifest = {'version': tag, 'firmware_revision': record['revision'], 'firmware_build': record['build'],
                    'update_protocol': 1, 'tool_version': tool_version, 'source_commit': record['source_commit'],
                    'tool_source_commit': tool_commit, 'original_tag': tag, 'backport': 'u1' if record['build'] else 'tool-refresh',
                    'local_preview': False, 'uncommitted_source_snapshot': False, 'hardware_verified': False}
        fw = dict(common)
        fw['SDK_LICENSE'] = (ROOT.parent / 'bouffalo_sdk/LICENSE').read_bytes()
        for name in ('ds5dongle-lctech616.bin', 'boot2_bl616_isp_release_v8.1.8.bin', 'partition.bin', 'partition_cfg_4M_nosec.toml', 'flash_prog_cfg.ini'):
            fw[name] = (tree / 'firmware/lctech616' / name).read_bytes()
        fw['README.txt'] = f'{tag} / {record["revision"]} {record["build"]}: historical firmware with USB-update backport.\nLCTech BL616 Full-Speed only. First manual flashing is required for original old firmware.\nRead UPDATES_CN.md. Not hardware verified.\n'.encode()
        fw['SHA256SUMS.txt'] = ''.join(hashlib.sha256(data).hexdigest() + '  ' + name + '\n' for name, data in fw.items() if name.endswith('.bin')).encode()
        ui = dict(common)
        ui['PicoSwitch2-APACHE-2.0.txt']=(ROOT/'lib/PicoSwitch2-APACHE-2.0.txt').read_bytes()
        for name in ('start-config.cmd', 'start-config.ps1'):
            ui[name] = (ROOT / name).read_bytes()
        for path in (ROOT / 'web').rglob('*'):
            if path.is_file() and '__pycache__' not in path.parts:
                ui[path.relative_to(ROOT).as_posix()] = path.read_bytes()
        ui['README.txt'] = f'Current configuration tool {tool_version}, paired with historical firmware {tag} / {record["build"]}.\nRun start-config.cmd. The UI version is independent from the selected firmware version.\n'.encode()
        paths = [folder / f'ds5dongle-switch-pro-lctech616-fs-{tag}.zip', folder / f'ds5dongle-local-config-{tag}.zip']
        pack_zip(paths[0], fw, {**manifest, 'board': 'lctech616', 'usb_speed': 'fs'})
        pack_zip(paths[1], ui, manifest)
        (folder / 'SHA256SUMS.txt').write_text(''.join(hashlib.sha256(path.read_bytes()).hexdigest() + '  ' + path.name + '\n' for path in paths), encoding='ascii')
        print(tag, 'packaged', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('action', choices=('prepare', 'package', 'backup', 'repair', 'validate', 'publish'))
    args = parser.parse_args()
    {'prepare':prepare,'package':package,'backup':backup,'repair':repair,'validate':validate,'publish':publish}[args.action]()
