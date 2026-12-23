
"""Native OpenBSD regression: disposable REGULAR images only, no doas or /dev."""
import hashlib
import os
from pathlib import Path
import subprocess
import struct
import tempfile

ROOT = Path(__file__).resolve().parent.parent
DRIVER = ROOT / "tests/resize_driver"
DEBUGFS = "/usr/local/sbin/debugfs"

def run(*args, ok=True):
    r = subprocess.run([str(x) for x in args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if (r.returncode == 0) != ok:
        raise AssertionError(f"{args}: status {r.returncode}\n{r.stdout.decode(errors='replace')}")
    return r.stdout

def resize_ext(image, size):
    app = os.environ.get('PM_RESIZE_GUI_APP')
    if not app:
        return run(DRIVER, 'run', image, size, 'growfs' if size == '64' else 'normal')
    env = dict(os.environ, PM_SELFTEST_RESIZE_APPLY_MIB=size,
               PM_SELFTEST_ASYNC='1', PM_SELFTEST_CONFIRM='1')
    r = subprocess.run([app, '--image', str(image), '--self-test'], env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
    log = ROOT/'tests/out'/f'resize-gui-{image.stem}-{size}.log'
    log.write_bytes(r.stdout)
    for marker in (b'RESIZE_UI PASS', b'RESIZE GUI dialog queued requested size',
                   b'RESIZE GUI Dry Run contains FS and table sequence',
                   b'RESIZE GUI APPLY completed and cleared queue',
                   b'RESIZE GUI reread confirms geometry', b'SELFTEST PASS'):
        if r.returncode or marker not in r.stdout:
            raise AssertionError(f'GUI resize failed: {log} (exit {r.returncode})')

def verify_ext_size(path, expected):
    with path.open('rb') as f:
        f.seek(1024); sb = f.read(1024)
    assert sb[56:58] == b'\x53\xef'
    blocks = struct.unpack_from('<I', sb, 4)[0]
    if struct.unpack_from('<I', sb, 96)[0] & 0x80:
        blocks |= struct.unpack_from('<I', sb, 0x150)[0] << 32
    block_size = 1024 << struct.unpack_from('<I', sb, 24)[0]
    assert blocks * block_size == expected, 'independent FS size mismatch'

def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def info(image):
    a = run(DRIVER, 'info', image, '0').decode().split()
    return int(a[0]), int(a[1]), a[2]

def extract(image, fs):
    start, size, _ = info(image)
    with open(image, 'rb') as i, open(fs, 'wb') as o:
        i.seek(start)
        left = size
        while left:
            data = i.read(min(left, 65536))
            assert data
            o.write(data)
            left -= len(data)
    return start

with tempfile.TemporaryDirectory(prefix='openparted-resize-') as folder:
    w = Path(folder)
    payload = w/'payload'
    payload.write_bytes(os.urandom(3 * 1048576))
    filler = w/'filler'
    filler.write_bytes(b'F' * (24 * 1048576))
    for scheme in ('gpt', 'mbr', 'nested-gpt', 'nested-mbr'):
        image = w/f'{scheme}-empty.img'
        run(DRIVER, 'init', image, scheme, 'empty')
        run(DRIVER, 'run', image, '16')
        assert info(image)[1] == 16 * 1048576
        run(DRIVER, 'run', image, '32')
        assert info(image)[1] == 32 * 1048576
        # OpenBSD may infer ext2fs from a Linux partition type even with no FS.
        run(DRIVER, 'run', image, '16', 'ambiguous')
        run(DRIVER, 'run', image, '32')
        original = digest(image)
        for size, flag in (('16','mounted'), ('16','move'), ('16','unsupported'), ('200','normal'), ('16','overflow'), ('16','stale')):
            run(DRIVER, 'run', image, size, flag, ok=False)
            assert digest(image) == original, flag
        run(DRIVER, 'block', image, '0')
        original = digest(image)
        run(DRIVER, 'run', image, '64', ok=False)
        assert digest(image) == original, 'no contiguous free space changed image'
        # Unknown nonzero bytes anywhere in the retained area also forbid shrink.
        start, _, _ = info(image)
        with image.open('r+b') as f:
            f.seek(start + 4096); f.write(b'unknown user data')
        original = digest(image)
        run(DRIVER, 'run', image, '16', ok=False)
        assert digest(image) == original
        print('PASS empty + mounted + move + unsupported + boundaries + nonzero:', scheme, flush=True)
        image.unlink()
        if os.environ.get('PM_RESIZE_GEOMETRY_ONLY'): continue
        for typ in ('ext2','ext3','ext4'):
            image = w/f'{scheme}-{typ}.img'
            run(DRIVER, 'init', image, scheme, typ)
            fs = w/'fs'
            start = extract(image, fs)
            # Allocate the retained file beyond the shrink boundary, then remove filler.
            # This forces resize2fs to relocate actual data, not just metadata.
            for command in (f'write {filler} /filler', f'write {payload} /payload', 'rm /filler'):
                run(DEBUGFS, '-w', '-R', command, fs)
            before_blocks = run(DEBUGFS, '-R', 'blocks /payload', fs)
            with image.open('r+b') as o, fs.open('rb') as i:
                o.seek(start)
                while data := i.read(65536): o.write(data)
            original = digest(image)
            run(DRIVER, 'run', image, '1', ok=False)
            assert digest(image) == original, 'too-small resize changed original'
            run(DRIVER, 'run', image, '16', 'swap-spoof', ok=False)
            assert digest(image) == original, 'spoofed FS changed original'
            for size in ('16','64'):
                resize_ext(image, size)
                assert info(image)[1] == int(size) * 1048576
                extract(image, fs)
                verify_ext_size(fs, int(size) * 1048576)
                run('/usr/local/sbin/e2fsck', '-fn', fs)
                output = w/'recovered'
                if output.exists(): output.unlink()
                run(DEBUGFS, '-R', f'dump /payload {output}', fs)
                assert digest(output) == digest(payload), (scheme, typ, size)
                if size == '16':
                    after_blocks = run(DEBUGFS, '-R', 'blocks /payload', fs)
                    assert before_blocks != after_blocks, 'test did not relocate payload blocks'
            print('PASS data relocation + SHA256 + shrink + grow + fsck + FS size:', scheme, typ, digest(payload), flush=True)
            image.unlink()
    # Native NTFS and FAT16/FAT32 shrink and grow.
    for scheme in ('gpt', 'mbr'):
        ntfs_img = w/f'{scheme}-ntfs.img'
        run(DRIVER, 'init', ntfs_img, scheme, 'NTFS')
        for size in ('16', '64'):
            resize_ext(ntfs_img, size)
            start, part_sz, _ = info(ntfs_img)
            assert part_sz == int(size) * 1048576
            with ntfs_img.open('rb') as f:
                f.seek(start)
                boot = f.read(512)
            assert boot[3:11] == b'NTFS    '
            tot_sec = struct.unpack_from('<Q', boot, 40)[0]
            assert abs(tot_sec * 512 - int(size) * 1048576) <= 65536
        print('PASS NTFS shrink + grow + boot sector size:', scheme, flush=True)
        ntfs_img.unlink()

        fat_img = w/f'{scheme}-fat.img'
        run(DRIVER, 'init', fat_img, scheme, 'FAT')
        for size in ('24', '64'):
            resize_ext(fat_img, size)
            start, part_sz, _ = info(fat_img)
            assert part_sz == int(size) * 1048576
            with fat_img.open('rb') as f:
                f.seek(start)
                bpb = f.read(512)
            tot16 = struct.unpack_from('<H', bpb, 19)[0]
            tot32 = struct.unpack_from('<I', bpb, 32)[0]
            ftot = tot16 if tot16 else tot32
            assert ftot * 512 == int(size) * 1048576
        # Verify FAT refuses shrink when a cluster beyond the new boundary is occupied.
        start, _, _ = info(fat_img)
        with fat_img.open('r+b') as f:
            f.seek(start)
            bpb = f.read(512)
            bps = struct.unpack_from('<H', bpb, 11)[0]
            rsvd = struct.unpack_from('<H', bpb, 14)[0]
            f.seek(start + rsvd * bps + 9000 * 2)
            f.write(struct.pack('<H', 0xFFFF))
        original = digest(fat_img)
        run(DRIVER, 'run', fat_img, '24', ok=False)
        assert digest(fat_img) == original, 'occupied FAT cluster shrink changed image'
        print('PASS FAT shrink + grow + BPB size + occupied cluster refusal:', scheme, flush=True)
        fat_img.unlink()

    # Native FFS shrink is explicitly unsupported and leaves all bytes intact.
    image = w/'ffs.img'
    run(DRIVER, 'init', image, 'gpt', 'ffs')
    original = digest(image)
    run(DRIVER, 'run', image, '16', ok=False)
    assert digest(image) == original
    print('RESIZE_TEST PASS', flush=True)
