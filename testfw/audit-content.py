#!/usr/bin/env python3
"""Root-only, isolated loop-image content regression; never accepts a device."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile


def run(*args, **kwargs):
    return sp.run(args, check=True, text=True, stdout=sp.PIPE, stderr=sp.STDOUT, **kwargs).stdout


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    assert os.geteuid() == 0, 'Run with sudo; this test creates its own loop image.'
    tool = str(Path(sys.argv[1]).resolve())
    root = Path(tempfile.mkdtemp(prefix='xfsrecover-content-'))
    image, mount = root / 'disk.img', root / 'mnt'
    loop = None
    mounted = False
    try:
        with image.open('wb') as f:
            f.truncate(800 * 1024 * 1024)
        loop = run('losetup', '--find', '--show', str(image)).strip()
        run('blockdev', '--setrw', loop)
        broken = root / 'bad-sb.img'
        broken.write_bytes(b'XFSB' + bytes(8192 - 4))
        invalid = sp.run([tool, '-q', str(broken)], stdout=sp.PIPE, stderr=sp.STDOUT)
        assert invalid.returncode > 0, invalid.stdout
        # Three non-power-of-two AGs, newer inode count layout enabled.
        run('mkfs.xfs', '-f', '-d', 'agcount=3', '-m', 'crc=1,reflink=1,rmapbt=1',
            '-i', 'nrext64=1', loop)
        mount.mkdir()
        run('mount', loop, str(mount)); mounted = True
        expected = {}
        for i in range(12):
            folder = mount / f'dir{i}' / 'nested' / 'deep'
            folder.mkdir(parents=True)
            f = folder / 'sparse.bin'
            with f.open('wb') as out:
                out.write(bytes([i + 1]) * 4096)
                out.seek(1024 * 1024 + 17)
                out.write(bytes([i + 33]) * 8191)
                out.truncate(2 * 1024 * 1024 + 7)
            expected[f.stat().st_ino] = (digest(f), f.stat().st_size)
        # A genuinely all-hole file, and an unwritten preallocation.
        for name in ('hole', 'unwritten', 'empty'):
            f = mount / name
            f.touch()
            if name != 'empty':
                with f.open('r+b') as out: out.truncate(65536)
            if name == 'unwritten': run('xfs_io', '-c', 'falloc 0 65536', str(f))
            expected[f.stat().st_ino] = (digest(f), f.stat().st_size)
        # Lose one inode's core; RMAP must retain the middle hole and label
        # the inferred end as estimated (it cannot recover trailing hole size).
        rmap_file = mount / 'rmap-only.bin'
        with rmap_file.open('wb') as f:
            f.write(b'R' * 4096)
            f.seek(1024 * 1024)
            f.write(b'M' * 4096)
        rmap_ino, rmap_sha = rmap_file.stat().st_ino, digest(rmap_file)
        os.sync()
        # Refuse output on a mounted source device before creating results.
        rejected = sp.run([tool, '-q', '-J', '-P', '-X', '-o', str(mount / 'bad-output'), loop],
                          stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
        assert rejected.returncode != 0 and not (mount / 'bad-output').exists(), rejected.stdout
        run('umount', str(mount)); mounted = False
        geometry = run('xfs_db', '-r', '-c', 'sb 0', '-c', 'p agblocks agblklog inopblog', loop)
        fields = {k.strip(): int(v.strip()) for k, v in
                  (line.split('=', 1) for line in geometry.splitlines() if '=' in line)}
        assert fields['agblocks'] & (fields['agblocks'] - 1), geometry
        assert any(ino >> (fields['agblklog'] + fields['inopblog']) for ino in expected), expected
        # Offline nlink injection retains valid extents and recomputes CRC.
        # This isolates recovery correctness from nondeterministic rm/log eviction.
        for ino in expected:
            result = run('xfs_db', '-x', '-c', f'inode {ino}', '-c', 'write core.nlinkv2 0', loop)
            assert 'core.nlinkv2 = 0' in result, result
        for field in ('core.mode', 'core.size', 'core.nextents'):
            result = run('xfs_db', '-x', '-c', f'inode {rmap_ino}', '-c', f'write {field} 0', loop)
            assert f'{field} = 0' in result, result
        # An O_RDWR open would now fail: verify all source opens are read-only.
        run('blockdev', '--setro', loop)
        rt_out = root / 'rt-output'
        rt_out.mkdir()
        rt_image = rt_out / 'rt.img'
        rt_image.write_bytes(b'RT-SOURCE' * 512)
        rt_sha = digest(rt_image)
        rejected = sp.run([tool, '-q', '-J', '-P', '-X', '-T', str(rt_image),
                           '-o', str(rt_out), loop], stdout=sp.PIPE, stderr=sp.STDOUT)
        assert rejected.returncode > 0 and digest(rt_image) == rt_sha, rejected.stdout
        assert not (rt_out / 'manifest.json').exists()
        out = root / 'recovered'
        run(tool, '-q', '-r', '-s', '-J', '-P', '-X', '-o', str(out), loop)
        entries = json.loads((out / 'manifest.json').read_text())['entries']
        for ino, (sha, size) in expected.items():
            matches = [e for e in entries if e.get('ino') == ino and e['type'] == 'C1']
            assert matches, f'missing inode {ino}'
            assert any((out / e['file']).stat().st_size == size and
                       digest(out / e['file']) == sha and e['status'] == 'UNVERIFIED'
                       for e in matches), f'content mismatch inode {ino}: {matches}'
        rmap_matches = [e for e in entries if e.get('ino') == rmap_ino and e['type'] == 'C5']
        assert rmap_matches and any(e['size_estimated'] and
               digest(out / e['file']) == rmap_sha for e in rmap_matches), rmap_matches
        tree_entries = [e for e in entries if e.get('tree')]
        assert len(tree_entries) >= 12, entries
        for e in tree_entries:
            assert (out / e['tree']).resolve(strict=True) == (out / e['file']).resolve()
        # Legacy checkpoint cannot discard the previously recovered manifest.
        (out / '.checkpoint').write_text(json.dumps({'version': 1, 'device': loop,
                                                     'passes_done': 1022}, separators=(',', ':')))
        run(tool, '-q', '-r', '-s', '-J', '-P', '-X', '-o', str(out), loop)
        again = json.loads((out / 'manifest.json').read_text())['entries']
        assert {e['file'] for e in entries} == {e['file'] for e in again}
        assert {e.get('tree') for e in entries} == {e.get('tree') for e in again}
        print(f'PASS: {len(expected)} exact SHA256 files; non-power-of-two AG, NREXT64, sparse, '
              'unwritten, empty, RMAP sparse content, deep tree, read-only source, checkpoint rebuild')
    except Exception:
        print(f'FAILED: artifacts retained at {root}', file=sys.stderr)
        raise
    finally:
        if mounted: sp.run(['umount', str(mount)], check=False)
        if loop:
            sp.run(['blockdev', '--setrw', loop], check=False)
            sp.run(['losetup', '-d', loop], check=False)
    shutil.rmtree(root)


if __name__ == '__main__':
    main()
