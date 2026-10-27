#!/usr/bin/env python3
"""Paired XFS recovery comparison. Root; creates only private loop images.

Every version receives a fresh sparse copy of each frozen image. Ground truth
is captured before corruption/deletion and is independent of recovery output.
No existing device is accepted. Output JSON preserves per-file evidence.
"""
import argparse
import collections
from contextlib import closing
import gzip
import hashlib
import io
import json
import mmap
import os
from pathlib import Path
import random
import re
import resource
import shutil
import signal
import sqlite3
import struct
import subprocess as sp
import time
import zipfile
import zlib

MIB = 1024 * 1024
SCENARIOS = ['mapping-32bit-counts', 'mapping-nrext64', 'bmbt-core', 'journal-core-loss',
             'rm-clean', 'rm-shutdown', 'rm-overwrite', 'reformat-xfs']


def run(*args):
    p = sp.run([str(a) for a in args], stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
    if p.returncode:
        raise RuntimeError(f'{args}: rc={p.returncode}\n{p.stdout}')
    return p.stdout


def sha(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        while data := f.read(4 * MIB): h.update(data)
    return h.hexdigest()


def save(path, value):
    temp = path.with_suffix(path.suffix + '.tmp')
    temp.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n')
    temp.replace(path)


def geometry(dev):
    text = run('xfs_db', '-r', '-c', 'sb 0', '-c',
               'p agblocks agblklog inopblog blocksize inodesize features_incompat', dev)
    return {k.strip(): int(v.strip(), 0) for k, v in
            (line.split('=', 1) for line in text.splitlines() if '=' in line)}


def patch(dev, ino, field, value):
    text = run('xfs_db', '-x', '-c', f'inode {ino}', '-c', f'write {field} {value}', dev)
    assert f'{field} = {value}' in text, text


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('wb') as f:
        f.write(data); f.flush(); os.fsync(f.fileno())


def truth(path, dest, kind):
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(path, dest)
    data = path.read_bytes()
    fingerprints = []
    # Avoid zero runs/common headers: only high-diversity, distinct samples.
    for pos in [64, len(data)//4, len(data)//2, 3*len(data)//4, max(0, len(data)-64)]:
        needle = data[pos:pos+32]
        if len(needle) == 32 and len(set(needle)) >= 8 and needle.hex() not in fingerprints:
            fingerprints.append(needle.hex())
    return dict(name=path.name, kind=kind, ino=path.stat().st_ino,
                size=len(data), sha256=hashlib.sha256(data).hexdigest(),
                original=str(dest), fingerprints=fingerprints)


def png(rng, side):
    def chunk(kind, data):
        return struct.pack('>I', len(data))+kind+data+struct.pack('>I', zlib.crc32(kind+data))
    pixels = b''.join(b'\0'+rng.randbytes(side*3) for _ in range(side))
    return (b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR', struct.pack('>IIBBBBB', side, side, 8, 2, 0, 0, 0))+
            chunk(b'IDAT', zlib.compress(pixels))+chunk(b'IEND', b''))


def corpus(mount, originals, seed):
    rng = random.Random(seed)
    records = []
    for i, size in enumerate([1024, 65536, 2*MIB]):
        for kind in ['text', 'random', 'zip', 'gzip', 'png', 'pdf', 'sqlite', 'sparse']:
            payload = rng.randbytes(size)
            path = mount / f'd{i}-{kind}' / f'victim-{i}.{kind}'
            path.parent.mkdir(parents=True, exist_ok=True)
            if kind == 'text':
                data = (f'XFS-AB-{seed}-{i}\n'.encode()+payload.hex().encode())[:size]
            elif kind == 'random': data = payload
            elif kind == 'zip':
                buf = io.BytesIO()
                with zipfile.ZipFile(buf, 'w', zipfile.ZIP_DEFLATED) as z:
                    info = zipfile.ZipInfo('payload.bin', date_time=(2020,1,1,0,0,0))
                    z.writestr(info, payload)
                data = buf.getvalue()
            elif kind == 'gzip': data = gzip.compress(payload, mtime=0)
            elif kind == 'png': data = png(rng, [16,128,512][i])
            elif kind == 'pdf':
                # Valid basic PDF with unique comment lines, xref and EOF.
                data = b'%PDF-1.4\n'
                for n in range(0, size, 64): data += b'%'+payload[n:n+64].hex().encode()+b'\n'
                offsets = []
                for n, body in enumerate([b'<</Type/Catalog/Pages 2 0 R>>',
                        b'<</Type/Pages/Kids[3 0 R]/Count 1>>',
                        b'<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 200]>>'],1):
                    offsets.append(len(data)); data += str(n).encode()+b' 0 obj\n'+body+b'\nendobj\n'
                xref = len(data); data += b'xref\n0 4\n0000000000 65535 f \n'
                data += b''.join(f'{off:010d} 00000 n \n'.encode() for off in offsets)
                data += f'trailer\n<</Size 4/Root 1 0 R>>\nstartxref\n{xref}\n%%EOF\n'.encode()
            elif kind == 'sqlite':
                with closing(sqlite3.connect(path)) as db:
                    with db:
                        db.execute('create table payload (id integer primary key, data blob)')
                        db.execute('insert into payload(data) values (?)', (payload,))
                with path.open('rb') as f: os.fsync(f.fileno())
                data = None
            else:
                logical = [65536,MIB,4*MIB][i]
                with path.open('wb') as f:
                    f.write(rng.randbytes(4096)); f.seek(logical//2)
                    f.write(rng.randbytes(4096)); f.truncate(logical+17)
                    f.flush(); os.fsync(f.fileno())
                data = None
            if data is not None: write(path, data)
            records.append(truth(path, originals/path.name, kind))
    return records


def fixture(root, scenario, seed, max_output_mib):
    case = root / f'{scenario}-{seed}'
    case.mkdir(); mount = case/'mnt'; mount.mkdir()
    image = case/'golden.img'; originals = case/'originals'; originals.mkdir()
    with image.open('wb') as f: f.truncate(800*MIB)
    dev = run('losetup', '--find', '--show', image).strip()
    mounted = False
    records = []
    metadata = dict(scenario=scenario, seed=seed)
    try:
        run('blockdev', '--setrw', dev)
        run('mkfs.xfs', '-f', '-d', 'agcount=3', '-m', 'crc=1,reflink=1,rmapbt=1',
            '-i', 'nrext64='+str(int(scenario != 'mapping-32bit-counts')), dev)
        metadata['geometry'] = geometry(dev)
        run('mount', '-o', 'nodiscard,noatime', dev, mount); mounted = True
        rng = random.Random(seed)
        if scenario.startswith('mapping-'):
            for i in range(12):
                path = mount/f'dir{i}'/'nested'/'deep'/f'sparse-{i}.bin'
                path.parent.mkdir(parents=True)
                with path.open('wb') as f:
                    f.write(rng.randbytes(4096)); f.seek(MIB+17)
                    f.write(rng.randbytes(8191)); f.truncate(2*MIB+7)
                    f.flush(); os.fsync(f.fileno())
                records.append(truth(path, originals/path.name, 'sparse'))
            for name in ['empty', 'all-hole', 'unwritten']:
                path = mount/name; path.touch()
                if name != 'empty':
                    with path.open('r+b') as f: f.truncate(65536)
                if name == 'unwritten': run('xfs_io', '-c', 'falloc 0 65536', path)
                records.append(truth(path, originals/name, name))
            path = mount/'rmap-sparse'
            with path.open('wb') as f:
                f.write(rng.randbytes(4096)); f.seek(MIB); f.write(rng.randbytes(4096))
            records.append(truth(path, originals/path.name, 'rmap-core-loss'))
            os.sync(); run('umount', mount); mounted = False
            for record in records:
                if record['kind'] == 'rmap-core-loss':
                    for field in ['core.mode','core.size','core.nextents']: patch(dev,record['ino'],field,0)
                else: patch(dev, record['ino'], 'core.nlinkv2', 0)
                if record['kind'] == 'unwritten':
                    bmap = run('xfs_db','-r','-c',f'inode {record["ino"]}','-c','bmap -d',dev)
                    metadata['unwritten_bmap'] = bmap
                    extents = re.findall(r'startblock\s+\d+\s+\((\d+)/(\d+)\)\s+count\s+(\d+)\s+flag\s+1',bmap)
                    assert extents, bmap
                    with open(dev,'r+b',buffering=0) as f:
                        for ag, block, count in extents:
                            offset=(int(ag)*metadata['geometry']['agblocks']+int(block))*4096
                            f.seek(offset)
                            poison = b'UNWRITTEN-POISON!'
                            length = int(count)*4096
                            f.write((poison*((length+len(poison)-1)//len(poison)))[:length])
            metadata['flags']=['-q','-r','-s','-J','-P','-X','-M',str(max_output_mib)]
        elif scenario in ['bmbt-core','journal-core-loss']:
            path = mount/'fragmented.bin'
            with path.open('wb') as f:
                for i in range(64): f.write(rng.randbytes(MIB))
            args=['xfs_io']
            for off in range(4096,64*MIB,8192): args += ['-c',f'fpunch {off} 4096']
            run(*args,path); run('xfs_io','-c','fsync',path)
            records.append(truth(path, originals/path.name, 'bmbt'))
            if scenario == 'journal-core-loss':
                path=mount/'extent.bin'; write(path,rng.randbytes(65536))
                records.append(truth(path, originals/path.name, 'dext'))
            os.sync(); run('umount',mount); mounted=False
            core=run('xfs_db','-r','-c',f'inode {records[0]["ino"]}','-c','p u3.bmbt.level',dev)
            assert '= 2' in core, core
            metadata['bmbt_root']=core
            for record in records:
                fields=['core.mode','core.size','core.nextents'] if scenario=='journal-core-loss' else ['core.nlinkv2']
                for field in fields: patch(dev,record['ino'],field,0)
            metadata['flags']=['-q','-r','-s','-P','-X','-M',str(max_output_mib)]
            if scenario=='bmbt-core': metadata['flags'].append('-J')
        else:
            records=corpus(mount,originals,seed); os.sync()
            if scenario!='reformat-xfs':
                # Directories survive; each victim file is genuinely unlinked.
                for record in records:
                    matches=list(mount.rglob(record['name'])); assert len(matches)==1
                    matches[0].unlink()
            if scenario=='rm-shutdown':
                metadata['shutdown_output']=run('xfs_io','-x','-c','shutdown -f',mount)
                run('umount',mount); mounted=False
            else:
                if scenario=='rm-overwrite':
                    for i in range(48): write(mount/f'replacement-{i}',rng.randbytes(4*MIB))
                os.sync(); run('umount',mount); mounted=False
                if scenario=='reformat-xfs':
                    run('mkfs.xfs','-K','-f','-d','agcount=3','-m','crc=1,reflink=1,rmapbt=1',
                        '-i','nrext64=1',dev)
            metadata['flags']=['-q','-r','-s','-M',str(max_output_mib)]
        for record in records:
            text=run('xfs_db','-r','-c',f'inode {record["ino"]}','-c','p core.gen',dev)
            record['post_damage_inode']=text.strip()
        metadata.update(records=records, image=str(image), image_sha256=sha(image))
        save(case/'fixture.json',metadata)
        print('PREPARED',case.name,len(records),flush=True)
        return case/'fixture.json'
    finally:
        if mounted: sp.run(['umount',str(mount)],check=False)
        sp.run(['losetup','-d',dev],check=False)


def output_files(out):
    # Raw filesystem walk, independent of broken/changed manifest tree paths.
    for folder in ['files','raw']:
        if (out/folder).exists():
            for p in sorted((out/folder).rglob('*')):
                if p.is_file() and not p.is_symlink(): yield p


def evaluate(out, records):
    paths=list(output_files(out))
    hashes={}; sizes={}; associated=collections.defaultdict(list)
    for p in paths:
        sizes[p]=p.stat().st_size; hashes[p]=sha(p)
        # Stable inode-prefixed data candidates, not bmbt fragments.
        match=re.match(r'^(\d+)_',p.name)
        if match: associated[int(match.group(1))].append(p)
    rows=[]
    for record in records:
        exact=[p for p in paths if sizes[p]==record['size'] and hashes[p]==record['sha256']]
        # Empty/all-zero objects are not uniquely identifiable by content.
        if not record['fingerprints']: exact=[p for p in exact if p in associated[record['ino']]]
        attributed=associated[record['ino']]
        wrong=[p for p in attributed if hashes[p]!=record['sha256'] or sizes[p]!=record['size']]
        row=dict(name=record['name'],kind=record['kind'],ino=record['ino'],
                 result='EXACT' if exact else 'MISS',evidence=[str(p.relative_to(out)) for p in exact],
                 associated_nonmatching=[str(p.relative_to(out)) for p in wrong],
                 same_inode_exact=any(p in attributed for p in exact))
        if not exact and record['fingerprints']:
            original=Path(record['original']).read_bytes()
            fingerprints=[bytes.fromhex(x) for x in record['fingerprints']]
            for p in paths:
                if not sizes[p]: continue
                with p.open('rb') as f, mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as data:
                    # A contiguous exact copy embedded in a larger output is
                    # recoverable by slicing but is not a standalone EXACT file.
                    if len(set(original[:64]))>=8:
                        pos=data.find(original[:64])
                        while pos>=0:
                            if pos+len(original)<=len(data) and hashlib.sha256(data[pos:pos+len(original)]).hexdigest()==record['sha256']:
                                row.update(result='EMBEDDED_FULL',evidence=[f'{p.relative_to(out)}@{pos}'])
                                break
                            pos=data.find(original[:64],pos+1)
                    if row['result']=='EMBEDDED_FULL': break
                    if sum(data.find(fp)>=0 for fp in fingerprints)>=min(2,len(fingerprints)):
                        row.update(result='PARTIAL',evidence=[str(p.relative_to(out))])
        rows.append(row)
    return dict(files=rows,counts=dict(collections.Counter(r['result'] for r in rows)),
                same_inode_exact=sum(r['same_inode_exact'] for r in rows),
                associated_nonmatching_candidates=sum(len(r['associated_nonmatching']) for r in rows),
                output_files=len(paths),logical_output_bytes=sum(sizes.values()))


def limits():
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    resource.setrlimit(resource.RLIMIT_AS,(2*1024*MIB,2*1024*MIB))
    resource.setrlimit(resource.RLIMIT_CPU,(300,300))


def compare(case_file,versions,root):
    meta=json.loads(case_file.read_text()); case=case_file.parent
    # Rotate version order by seed to avoid always giving the new version a warm cache.
    n=meta['seed']%len(versions); order=versions[n:]+versions[:n]
    for label,revision,binary in order:
        target=case/label; result_file=target/'result.json'
        if result_file.exists(): continue
        target.mkdir(exist_ok=True); source=target/'input.img'; out=target/'RECOVER'
        if out.exists(): raise RuntimeError(f'Incomplete run output exists: {out}; use a fresh work directory')
        run('cp','--sparse=always',meta['image'],source)
        before=sha(source); assert before==meta['image_sha256']
        command=[binary,*meta['flags'],'-o',str(out),str(source)]
        started=time.monotonic(); timed_out=False
        with (target/'run.log').open('wb') as log:
            process=sp.Popen(command,stdout=log,stderr=sp.STDOUT,start_new_session=True,preexec_fn=limits)
            try: rc=process.wait(timeout=360)
            except sp.TimeoutExpired:
                os.killpg(process.pid,signal.SIGKILL); rc=process.wait(); timed_out=True
        elapsed=time.monotonic()-started
        source_unchanged=sha(source)==before
        measured=evaluate(out,meta['records'])
        try:
            manifest=json.loads((out/'manifest.json').read_text())
            copied=manifest.get('stats',{}).get('bytes_recovered')
        except (OSError,ValueError): copied=None
        quota_mib=int(meta['flags'][meta['flags'].index('-M')+1])
        measured.update(reported_copied_bytes=copied,
                        quota_reached=copied is not None and copied>=quota_mib*MIB,
                        allocated_output_bytes=sum(p.stat().st_blocks*512 for p in output_files(out)))
        measured.update(version=label,revision=revision,binary_sha256=sha(binary),
                        scenario=meta['scenario'],seed=meta['seed'],image_sha256=before,
                        source_unchanged=source_unchanged,returncode=rc,timeout=timed_out,
                        elapsed_seconds=round(elapsed,3),command=command)
        save(result_file,measured); source.unlink()
        assert source_unchanged, f'{label} changed source image'
        print('RESULT',case.name,label,'rc',rc,measured['counts'],flush=True)
    results=[json.loads(p.read_text()) for p in sorted(root.glob('*/*/result.json'))]
    save(root/'results.json',results)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--work',type=Path,required=True)
    p.add_argument('--version',action='append',required=True,help='label:commit:absolute-binary')
    p.add_argument('--max-output-mib', type=int, default=4096)
    p.add_argument('--seeds',type=int,nargs='+',default=[20261027,20261028])
    p.add_argument('--scenarios',nargs='+',choices=SCENARIOS,default=SCENARIOS)
    args=p.parse_args()
    assert os.geteuid()==0, 'Run as root; only new task-owned loop images are used.'
    assert args.max_output_mib > 0
    assert len({v.split(':',2)[0] for v in args.version}) == len(args.version)
    root=args.work.resolve(); root.mkdir(parents=True,exist_ok=True)
    versions=[v.split(':',2) for v in args.version]
    for label,revision,binary in versions:
        assert re.fullmatch(r'[a-zA-Z0-9_-]+',label) and Path(binary).is_absolute() and Path(binary).is_file()
    config=dict(versions=versions,seeds=args.seeds,scenarios=args.scenarios,max_output_mib=args.max_output_mib)
    if (root/'config.json').exists(): assert json.loads((root/'config.json').read_text())==config
    else: save(root/'config.json',config)
    for seed in args.seeds:
        for scenario in args.scenarios:
            case_file=root/f'{scenario}-{seed}'/'fixture.json'
            if not case_file.exists(): case_file=fixture(root,scenario,seed,args.max_output_mib)
            compare(case_file,versions,root)


if __name__=='__main__': main()
