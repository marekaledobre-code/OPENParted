
"""Root-only OpenBSD integration. Writes ONLY to a private image on a previously free vnd.
Run: doas /usr/local/bin/python3 tests/test_resize_vnd.py
Never accepts a disk name, image path or backend path from the caller.
"""
import glob
import hashlib
import struct
import os
from pathlib import Path
import pwd
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BACKEND = ROOT/'bin/pm-device-backend'
DRIVER = ROOT/'tests/resize_driver'
PLANNER = ROOT/'tests/resize_device_plan'
HELPER = ROOT/'bin/pm-priv-helper'
DEBUGFS = '/usr/local/sbin/debugfs'
MIB = 1048576

def run(*args):
    r = subprocess.run([str(x) for x in args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        raise RuntimeError(f'{args}: exit={r.returncode}\n{r.stdout.decode(errors="replace")}')
    return r.stdout.decode(errors='replace')

def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def geometry(image):
    start, size, fs = run(DRIVER, 'info', image, '0').split()
    return int(start), int(size), fs

def extract(image, target):
    start, size, _ = geometry(image)
    with image.open('rb') as source, target.open('wb') as dest:
        source.seek(start)
        left = size
        while left:
            data = source.read(min(left, 65536))
            if not data: raise RuntimeError('Short filesystem read')
            dest.write(data)
            left -= len(data)
    return start, size

def ext_blocks(path):
    with path.open('rb') as f:
        f.seek(1024)
        sb = f.read(1024)
    if len(sb) != 1024 or sb[56:58] != b'\x53\xef':
        raise RuntimeError('Invalid ext superblock')
    count = struct.unpack_from('<I', sb, 4)[0]
    if struct.unpack_from('<I', sb, 96)[0] & 0x80:
        count |= struct.unpack_from('<I', sb, 0x150)[0] << 32
    return count * (1024 << struct.unpack_from('<I', sb, 24)[0])

def gpt_identity(image):
    with image.open('rb') as f:
        f.seek(512); header = f.read(512)
        if header[:8] != b'EFI PART':
            raise RuntimeError('Missing GPT header')
        lba = struct.unpack_from('<Q', header, 72)[0]
        count, size = struct.unpack_from('<II', header, 80)
        if not (0 < count <= 4096 and 128 <= size <= 1024):
            raise RuntimeError('Invalid GPT dimensions')
        f.seek(lba * 512); entries = f.read(count * size)
        if len(entries) != count * size:
            raise RuntimeError('Short GPT entry read')
        # Slot, type/unique GUID, start, attributes, name, vendor bytes.
        # Only the ending LBA may change during RESIZE.
        return header[56:72], tuple(
            (i, entries[i*size:i*size+40], entries[i*size+48:(i+1)*size])
            for i in range(count) if entries[i*size:i*size+16] != bytes(16))

def state(vnd):
    return run('/sbin/vnconfig', '-l', vnd)

def ours(vnd, image):
    if str(image) not in state(vnd):
        raise RuntimeError('Refusing operation: vnd is not backed by our private image')

if os.geteuid() != 0:
    raise SystemExit('Root required: doas /usr/local/bin/python3 tests/test_resize_vnd.py')
owner = pwd.getpwnam(os.environ.get('DOAS_USER', 'root')).pw_uid
folder = tempfile.mkdtemp(prefix='pm-resize-vnd-')
w = Path(folder)
try:
    payload = w/'payload'
    payload.write_bytes(os.urandom(3 * MIB))
    filler = w/'filler'
    filler.write_bytes(b'F' * (24 * MIB))
    fs_copy = w/'filesystem'
    for scheme in ('gpt','mbr','nested-gpt','nested-mbr'):
        for fs in ('empty','ext2','ext3','ext4','ffs'):
            if fs == 'ffs' and not scheme.startswith('nested'): continue
            image = w/'disk.img'
            run(DRIVER, 'init', image, scheme, fs)
            initial_start, _, _ = geometry(image)
            before_blocks = None
            if fs.startswith('ext'):
                extract(image, fs_copy)
                for command in (f'write {filler} /filler', f'write {payload} /payload', 'rm /filler'):
                    run(DEBUGFS, '-w', '-R', command, fs_copy)
                before_blocks = run(DEBUGFS, '-R', 'blocks /payload', fs_copy)
                run('/usr/local/sbin/e2fsck', '-fn', fs_copy)
                with image.open('r+b') as dest, fs_copy.open('rb') as source:
                    dest.seek(initial_start)
                    while data := source.read(65536): dest.write(data)
                    dest.flush(); os.fsync(dest.fileno())
            initial_gpt = gpt_identity(image) if 'gpt' in scheme else None
            vnd = None
            for path in sorted(glob.glob('/dev/rvnd*c')):
                name = Path(path).name[1:-1]
                if re.fullmatch(r'vnd[0-9]+', name) and f'{name}: not in use' in state(name):
                    run('/sbin/vnconfig', name, image)
                    vnd = name
                    break
            if vnd is None: raise RuntimeError('No free vnd; existing devices unchanged')
            try:
                ours(vnd, image)
                for size in ([64] if fs == 'ffs' else [16,64]):
                    d = w/f'{scheme}-{fs}-{size}-plan'
                    d.mkdir(mode=0o700)
                    plan = d/'plan'
                    run(PLANNER, vnd, plan, size)
                    os.chown(plan, owner, -1); os.chmod(plan, 0o600)
                    os.chown(d, owner, -1); os.chmod(d, 0o700)
                    ours(vnd, image)
                    run(BACKEND, '--check', plan)
                    run(BACKEND, '--apply', plan)
                    result = (d/'result').read_text()
                    (w/f'{scheme}-{fs}-{size}-result.txt').write_text(result)
                    if 'status=ok\n' not in result: raise RuntimeError(result)
                    ours(vnd, image)
                    if initial_gpt is not None and gpt_identity(image) != initial_gpt:
                        raise RuntimeError('GPT identity, slot, start or metadata changed during RESIZE')
                    start, actual_size = extract(image, fs_copy)
                    if start != initial_start or actual_size != size * MIB:
                        raise RuntimeError('Partition geometry differs from requested resize')
                    label = run('/sbin/disklabel', vnd)
                    (w/f'{scheme}-{fs}-{size}-disklabel.txt').write_text(label)
                    helper = run(HELPER, '--read', vnd)
                    (w/f'{scheme}-{fs}-{size}-helper.txt').write_text(helper)
                    if '@@EXT@@' not in helper:
                        raise RuntimeError('Helper lacks resize metadata protocol')
                    if fs.startswith('ext'):
                        if ext_blocks(fs_copy) != size * MIB:
                            raise RuntimeError('Filesystem size differs from requested resize')
                        run('/usr/local/sbin/e2fsck', '-fn', fs_copy)
                        recovered = w/'recovered'
                        if recovered.exists(): recovered.unlink()
                        run(DEBUGFS, '-R', f'dump /payload {recovered}', fs_copy)
                        if digest(recovered) != digest(payload):
                            raise RuntimeError('SHA256 mismatch after resize')
                        if size == 16 and run(DEBUGFS, '-R', 'blocks /payload', fs_copy) == before_blocks:
                            raise RuntimeError('Test did not relocate payload blocks')
                        if f'{start} {actual_size} {fs} 1' not in helper.splitlines():
                            raise RuntimeError('Helper ext geometry/readiness mismatch')
                        print('VND DATA PASS', scheme, fs, size, digest(recovered), flush=True)
                    elif fs == 'ffs':
                        run('/sbin/fsck_ffs', '-fn', fs_copy)
                print('VND PASS', scheme, fs, vnd, flush=True)
            finally:
                ours(vnd, image)
                run('/sbin/vnconfig', '-u', vnd)
            image.unlink()
    print('Verification evidence:', w, flush=True)
    print('RESIZE_VND_TEST PASS', flush=True)
except BaseException:
    print('Test stopped; retained evidence/backing image:', w, flush=True)
    raise
