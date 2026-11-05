"""Concurrent Extract jobs and immutable latest.txt snapshots. Inputs are read statically."""
import argparse
import ctypes
from ctypes import wintypes as w
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import time
import uuid
import zipfile


kernel = ctypes.WinDLL('kernel32', use_last_error=True)
kernel.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE]
kernel.CreateFileW.restype = w.HANDLE
kernel.ReadFile.argtypes = [w.HANDLE, w.LPVOID, w.DWORD, ctypes.POINTER(w.DWORD), w.LPVOID]
kernel.SetFilePointerEx.argtypes = [w.HANDLE, ctypes.c_longlong, w.LPVOID, w.DWORD]
kernel.CloseHandle.argtypes = [w.HANDLE]


def open_record(path, share=7):
    handle = kernel.CreateFileW(str(path), 0x80000000, share, None, 3, 0x00200000, None)
    assert handle != ctypes.c_void_p(-1).value, (path, ctypes.get_last_error())
    return handle


def read_record(handle):
    assert kernel.SetFilePointerEx(handle, 0, None, 0), ctypes.get_last_error()
    buffer = ctypes.create_string_buffer(65536)
    size = w.DWORD()
    assert kernel.ReadFile(handle, buffer, len(buffer), ctypes.byref(size), None), ctypes.get_last_error()
    return buffer.raw[:size.value].decode('utf-8')


def read_latest(path):
    handle = open_record(path)
    try:
        value = read_record(handle)
        assert str(uuid.UUID(value)) == value.lower(), value
        return value
    finally:
        kernel.CloseHandle(handle)


def file_hash(path):
    result = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            result.update(block)
    return result.hexdigest()


def job_directories(log_directory, pids):
    result = {}
    for log in log_directory.glob('*.log'):
        for line in log.read_text(encoding='utf-8').splitlines():
            entry = json.loads(line)
            if entry['pid'] in pids and entry['event'] == 'job.created':
                result[entry['pid']] = Path(entry['message'].split('; directory=', 1)[1])
    assert set(result) == set(pids), (result, pids)
    return result


def check_output(output):
    folder, = output.iterdir()
    report = json.loads((folder / '_extract-report.json').read_text(encoding='utf-8'))
    assert report['status'] == 'complete' and report['contentComplete'], report
    assert report['files']
    for entry in report['files']:
        file = folder / entry['path']
        assert file.stat().st_size == entry['size'] and file_hash(file) == entry['sha256'], file
        if entry['sourceHashAlgorithm']:
            assert entry['sourceHashVerified'], entry
    assert sum(f['size'] for f in report['files']) == report['totalBytes']
    return dict(files=len(report['files']), bytes=report['totalBytes'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--executable', required=True, type=Path)
    parser.add_argument('--work-root', required=True, type=Path)
    parser.add_argument('--package', action='append', default=[], type=Path)
    parser.add_argument('--rounds', type=int, default=3)
    args = parser.parse_args()
    assert 1 <= args.rounds <= 20
    root = args.work_root.resolve() / uuid.uuid4().hex
    root.mkdir(parents=True)
    executable = root / 'Extract.exe'
    shutil.copy2(args.executable, executable)
    fixtures = []
    for i in range(8):
        package = root / f'fixture-{i}.zip'
        with zipfile.ZipFile(package, 'w', zipfile.ZIP_DEFLATED) as archive:
            archive.writestr('中文.txt', f'Known file {i}\n'.encode())
            archive.writestr('payload.bin', bytes(range(256)) * (4096 + i))
        fixtures.append(package)
    packages = [p.resolve() for p in args.package] or fixtures
    assert len(packages) >= 2, 'Supply at least two installers'
    before_hashes = {p: file_hash(p) for p in packages}

    def begin(package, output):
        output.mkdir()
        return subprocess.Popen([str(executable), '--quiet', '--layout', 'original', '--output',
                                 str(output), str(package)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def finish(process):
        stdout, stderr = process.communicate(timeout=120)
        assert process.returncode == 0, (process.pid, process.returncode, stdout.decode('utf-8'), stderr.decode('utf-8'))

    # Seed a record owned by this test so an unrelated previous job is never altered.
    seed = begin(fixtures[0], root / 'seed')
    finish(seed)
    seed_job = job_directories(root / 'log', [seed.pid])[seed.pid]
    latest = seed_job.parent / 'latest.txt'
    assert read_latest(latest) == seed_job.name
    records = []
    snapshots = 0
    active = []
    held = None
    try:
        for round_index in range(args.rounds):
            held = open_record(latest)
            previous = read_record(held)
            destinations = [root / f'round-{round_index}-{i}' for i in range(len(packages))]
            active = [begin(package, output) for package, output in zip(packages, destinations)]
            assert sum(p.poll() is None for p in active) >= 2, 'Jobs did not overlap'
            deadline = time.monotonic() + 120
            while any(p.poll() is None for p in active):
                value = read_latest(latest)
                job = latest.parent / value
                assert (job / 'state.txt').is_file() and (job / 'summary.txt').is_file(), job
                snapshots += 1
                assert time.monotonic() < deadline, 'Concurrent jobs timed out'
                time.sleep(.005)
            for process in active:
                finish(process)
            jobs = job_directories(root / 'log', [p.pid for p in active])
            assert read_latest(latest) in {job.name for job in jobs.values()}
            assert read_record(held) == previous, 'A reader observed a partial overwrite'
            kernel.CloseHandle(held)
            held = None
            for package, output, process in zip(packages, destinations, active):
                job = jobs[process.pid]
                assert (job / 'state.txt').read_text(encoding='utf-8') == 'finished'
                assert '文件提取完成' in (job / 'summary.txt').read_text(encoding='utf-8')
                records.append(dict(round=round_index + 1, package=package.name, job=job.name, **check_output(output)))
            active = []
            print(f'Round {round_index + 1}: {len(packages)} concurrent extractions verified', flush=True)

        # Emulate a brief reader from an older Extract which does not share delete access.
        before_temps = set(latest.parent.glob('.*.tmp'))
        held = open_record(latest, share=3)
        previous = read_record(held)
        process = begin(fixtures[0], root / 'blocked-reader')
        active = [process]
        deadline = time.monotonic() + 5
        while set(latest.parent.glob('.*.tmp')) == before_temps:
            assert process.poll() is None, process.communicate()
            assert time.monotonic() < deadline, 'No pending latest.txt update'
            time.sleep(.005)
        time.sleep(.1)
        assert process.poll() is None, process.communicate()
        assert read_record(held) == previous
        kernel.CloseHandle(held)
        held = None
        finish(process)
        job = job_directories(root / 'log', [process.pid])[process.pid]
        assert read_latest(latest) == job.name
        check_output(root / 'blocked-reader')
        active = []
        assert set(latest.parent.glob('.*.tmp')) == before_temps, 'Record update left a temporary file'
        held = open_record(latest, share=3)
        previous = read_record(held)
        process = begin(fixtures[0], root / 'persistent-lock')
        active = [process]
        stdout, stderr = process.communicate(timeout=10)
        assert process.returncode == 30 and 'latest.txt' in stderr.decode('utf-8'), (stdout, stderr)
        assert read_record(held) == previous and not list((root / 'persistent-lock').iterdir())
        assert set(latest.parent.glob('.*.tmp')) == before_temps
        kernel.CloseHandle(held)
        held = None
        active = []
        assert all(file_hash(p) == digest for p, digest in before_hashes.items()), 'An input was modified'
    finally:
        if held is not None:
            kernel.CloseHandle(held)
        for process in active:
            if process.poll() is None:
                process.kill()
            process.communicate()
    summary = dict(rounds=args.rounds, concurrency=len(packages), latestSnapshots=snapshots,
                   heldReader='passed', transientLock='passed', persistentLock='reported', extractions=records)
    (root / 'validation.json').write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding='utf-8')
    print(f'Passed concurrent job records: {root}', flush=True)


if __name__ == '__main__':
    main()
