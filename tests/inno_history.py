"""Offline Inno regression tests. Optional --compiler paths must point to official fixture compilers."""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


def word(value):
    return struct.pack('<I', value)


def string(value):
    return word(len(value)) + value


def old_block(data):
    body = zlib.compress(data)
    header = struct.pack('<II', len(body), len(data))
    framed = b''.join(word(zlib.crc32(body[i:i + 4096])) + body[i:i + 4096] for i in range(0, len(body), 4096))
    return word(zlib.crc32(header)) + header + framed


def win1_fixture(win16, files, *, bad_digest=False, bad_slice=False, split=False, setup_id=None):
    # 1.2.16's Struct.pas and SetupEnt.pas. No executable code in this DOS stub.
    integer = (lambda n: struct.pack('<H', n)) if win16 else word
    payload, file_records, locations = bytearray(), bytearray(), bytearray()
    count = 0
    for name, data in files:
        external = data is None
        fields = string(b'{src}\\external.bin' if external else b'') + string(name) + string(b'') + bytes(8)
        location = (0xffff if win16 else 0xffffffff) if external else count
        fields += integer(location) + integer(0) + bytes(4 + 1 + 2 + 1)
        file_records += string(fields)
        if external:
            continue
        count += 1
        packed = zlib.compress(data)
        locations += integer(2 if bad_slice else 1) * 2
        locations += struct.pack('<IIII', (12 if split else 0) + len(payload), len(data), len(packed), zlib.adler32(data) ^ bad_digest)
        locations += bytes((12 if win16 else 16) + 1)
        payload += b'zlb\x1a' + packed
    counts = (0, len(files), count, 0, 0, 0, 0, 0, 0, 0)
    header = bytes(7 * 4) + b''.join(integer(i) for i in counts) + integer(0) * 3
    header += bytes(24 + (3 if win16 else 4))
    data_id = setup_id or b'i1.2.10--' + (b'16' if win16 else b'32') + b'\x1a'
    metadata = data_id + old_block(string(header) + word(0) + file_records) + old_block(locations)
    stub = bytearray(64)
    stub[:2] = b'MZ'
    start = len(stub) if split else len(stub) + len(payload)
    offset = start + len(metadata)
    struct.pack_into('<4sII', stub, 0x30, b'Inno', offset, offset ^ 0xffffffff)
    table = b'rDlPtS02\x87eVx' + struct.pack('<8I', offset + 44, 0, 0, 0, 0, 0, start, 0 if split else len(stub))
    if split:
        volume_id = b'idska' + (b'16' if win16 else b'32') + b'\x1a'
        return stub + metadata + table, volume_id + word(12 + len(payload)) + payload
    return stub + payload + metadata + table


def run(exe, *args, expected=0, layout='original'):
    result = subprocess.run([str(exe), '--quiet', '--layout', layout, *map(str, args)],
                            capture_output=True, encoding='utf-8', timeout=60)
    if result.returncode != expected:
        raise AssertionError(f'{args}: expected {expected}, got {result.returncode}\n{result.stdout}\n{result.stderr}')
    return result.stdout


def verify(exe, package, expected, version=None, missing=()):
    listed = json.loads(run(exe, '--list', package))
    before = set(package.parent.glob('*_extracted*'))
    run(exe, package, expected=299 if missing else 0)
    dirs = set(package.parent.glob('*_extracted*')) - before
    assert len(dirs) == 1, dirs
    output = dirs.pop()
    report = json.loads((output / '_extract-report.json').read_text(encoding='utf-8'))
    assert report['status'] == ('partial' if missing else 'complete') and listed['status'] == 'listed'
    for catalog in (report, listed):
        assert catalog['contentComplete'] == (not missing)
        assert [(f['sourceExpression'], f['destinationExpression']) for f in catalog.get('missingExternalFiles', [])] == list(missing)
    assert listed['formatVersion'] == report['formatVersion'] and (not version or report['formatVersion'] == version)
    assert [f['path'] for f in listed['files']] == [f['path'] for f in report['files']]
    entries = {f['path']: f for f in report['files']}
    for name, data in expected.items():
        f = entries[name]
        assert f['sourceHashVerified'] and (output / name).read_bytes() == data
        assert f['size'] == len(data) and f['sha256'] == hashlib.sha256(data).hexdigest()
    return report['formatVersion']


def synthetic(exe, root):
    files = [(b'{app}\\one.bin', b'known bytes\n' * 5809), (b'{app}\\empty', b'')]
    expected = {'app/one.bin': files[0][1], 'app/empty': b''}
    for win16 in (True, False):
        package = root / f'legacy-{16 if win16 else 32}.exe'
        valid = win1_fixture(win16, files)
        package.write_bytes(valid)
        verify(exe, package, expected, f'1.2.10 ({16 if win16 else 32}-bit)')
        if ctypes.windll.kernel32.GetACP() == 936:
            # The second byte of a GBK character can be 0x5c, the ASCII backslash.
            name = '中文' + bytes.fromhex('815c').decode('gbk') + '.txt'
            ansi = root / f'ansi-path-{win16}.exe'
            ansi.write_bytes(win1_fixture(win16, [(('{app}\\' + name).encode('gbk'), b'ansi')]))
            verify(exe, ansi, {'app/' + name: b'ansi'})
        mixed = root / f'mixed-{win16}.exe'
        mixed.write_bytes(win1_fixture(win16, files + [(b'{app}\\absent.bin', None)]))
        verify(exe, mixed, expected, missing=[('{src}\\external.bin', '{app}\\absent.bin')])
        compact = root / f'compact-{win16}'
        compact.mkdir()
        run(exe, '--output', compact, mixed, expected=299, layout='compact')
        report = json.loads(next(compact.glob('*/_extract-report.json')).read_text(encoding='utf-8'))
        assert report['status'] == 'partial' and not report['contentComplete'] and report['nestedComplete']
        assert report['missingExternalFiles'] == [dict(sourceExpression='{src}\\external.bin',
                                                      destinationExpression='{app}\\absent.bin', package='p0')]
        split = root / f'split-{win16}.exe'
        main, volume = win1_fixture(win16, files, split=True)
        split.write_bytes(main)
        run(exe, split, expected=30)
        split.with_suffix('.1').write_bytes(volume)
        verify(exe, split, expected)
        split.with_suffix('.1').write_bytes(volume[:-1])
        run(exe, split, expected=13)
        bad_pointer = valid.copy()
        bad_pointer[0x38] ^= 1
        bad_crc = valid.copy()
        header_start = valid.index(b'i1.2.10--') + 12
        bad_crc[header_start] ^= 1
        bad_version = valid.copy()
        bad_version[header_start - 9] = ord('9')
        for i, (data, status) in enumerate([
            (bad_pointer, 13), (bad_crc, 13), (bad_version, 50),
            (win1_fixture(win16, files, setup_id=b'Inno Setup Setup Data (4.2.4)'.ljust(64, b'\0')), 50),
            (win1_fixture(win16, files, bad_digest=True), 13),
            (win1_fixture(win16, files, bad_slice=True), 13),
            (win1_fixture(win16, [(b'{app}\\..\\outside', b'x')]), 5),
        ]):
            p = root / f'bad-{win16}-{i}.exe'
            p.write_bytes(data)
            before = set(root.iterdir())
            run(exe, p, expected=status)
            assert set(root.iterdir()) == before


def compile_fixture(compiler, exe, root):
    # The official compiler enables its CALL filter for an x86 PE signature.
    # Supply only recognisable header fields, without sections or an entry point.
    payload = bytearray(b'known payload\n' * 11317)
    payload[:256] = bytes(256)
    payload[:2] = b'MZ'
    struct.pack_into('<I', payload, 0x3c, 128)
    struct.pack_into('<IH', payload, 128, 0x4550, 0x14c)
    for offset in (299, 65533, 65542, 131069):
        payload[offset:offset + 5] = b'\xe8\xff\xff\x00\xff'
    payload[-3:] = b'\xe8\x42\x00'
    (root / 'payload.bin').write_bytes(payload)
    script = root / 'fixture.iss'
    script.write_text('[Setup]\nAppName=Extract test\nAppVerName=Extract test 1\n'
                      'DefaultDirName={pf}\\InnoFixture\nDefaultGroupName=InnoFixture\n'
                      'OutputBaseFilename=fixture\nOutputDir=.\n[Files]\n'
                      'Source: "payload.bin"; DestDir: "{app}"\n'
                      'Source: "payload.bin"; DestDir: "{app}\\alias"; DestName: "copy.bin"\n', encoding='ascii')
    if compiler.name.lower() != 'iscc.exe':
        raise ValueError(f'Use the official command-line ISCC.exe for unattended compilation: {compiler}')
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    # Pre-Vista ISCC binaries have no UAC manifest. Compile with the current user's rights.
    env = dict(os.environ, __COMPAT_LAYER='RunAsInvoker')
    result = subprocess.run([str(compiler), str(script)], cwd=root, env=env,
                            capture_output=True, startupinfo=startup, timeout=90)
    if result.returncode or not (root / 'fixture.exe').is_file():
        raise AssertionError(f'{compiler}: {result.returncode}\n{result.stdout!r}\n{result.stderr!r}')
    return verify(exe, root / 'fixture.exe', {'app/payload.bin': bytes(payload), 'app/alias/copy.bin': bytes(payload)})


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def archive_record(package, output, report):
    # This digest covers the full original-layout inventory, including aliases and empty files.
    tree = hashlib.sha256()
    for entry in sorted(report['files'], key=lambda f: f['path']):
        path = output / entry['path']
        assert entry['sourceHashVerified'] and path.stat().st_size == entry['size']
        assert sha256_file(path) == entry['sha256'], path
        row = json.dumps([entry['path'], entry['size'], entry['sha256']], ensure_ascii=False, separators=(',', ':'))
        tree.update((row + '\n').encode('utf-8'))
    return dict(sha256=sha256_file(package), layout=report['formatVersion'], status=report['status'],
                files=len(report['files']), bytes=report['totalBytes'], treeSha256=tree.hexdigest(),
                missing=[f['sourceExpression'] for f in report.get('missingExternalFiles', [])])


def verify_archives(exe, directories, root):
    manifest = Path(__file__).resolve().parents[1] / 'docs/data/validation-inno-history.json'
    expected = json.loads(manifest.read_text(encoding='utf-8'))
    for directory in directories:
        packages = sorted(directory.resolve().glob('*.exe'))
        assert packages, directory
        for package in packages:
            baseline = expected[package.name]
            listed = json.loads(run(exe, '--list', package))
            with tempfile.TemporaryDirectory(dir=root) as temporary:
                run(exe, '--output', temporary, package, expected=299 if baseline['status'] == 'partial' else 0)
                output, = Path(temporary).iterdir()
                report = json.loads((output / '_extract-report.json').read_text(encoding='utf-8'))
                assert listed['status'] == 'listed' and listed['formatVersion'] == report['formatVersion']
                assert listed['contentComplete'] == report['contentComplete'] == (baseline['status'] == 'complete')
                assert listed.get('missingExternalFiles', []) == report.get('missingExternalFiles', [])
                assert [f['path'] for f in listed['files']] == [f['path'] for f in report['files']]
                assert archive_record(package, output, report) == baseline, package
        print(f'Verified {len(packages)} official installers in {directory}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--executable', required=True, type=Path)
    parser.add_argument('--work-root', required=True, type=Path)
    parser.add_argument('--compiler', action='append', type=Path, default=[])
    parser.add_argument('--archive-dir', action='append', type=Path, default=[],
                        help='Verify official installer EXEs in this directory against the historical manifest')
    args = parser.parse_args()
    exe = args.executable.resolve()
    args.work_root.mkdir(exist_ok=True, parents=True)
    root = Path(tempfile.mkdtemp(dir=args.work_root.resolve()))
    synthetic(exe, root)
    if args.archive_dir:
        verify_archives(exe, args.archive_dir, root)
    for i, compiler in enumerate(args.compiler):
        folder = root / f'compiler-{i}'
        folder.mkdir()
        version = compile_fixture(compiler.resolve(), exe, folder)
        print(f'{compiler} -> {version}', flush=True)
    print(f'Passed historical Inno fixtures: {root}')


if __name__ == '__main__':
    main()
