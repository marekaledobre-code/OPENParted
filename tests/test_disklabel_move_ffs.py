# Real FFS images through the same copier and GUI; vnd coverage is separate.
import os, struct, subprocess, tempfile
from pathlib import Path
root = Path(__file__).resolve().parent.parent

def run(*args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, **kw).stdout

def parts(image):
    with image.open('rb') as f:
        f.seek(2049 * 512)
        label = f.read(512)
    # OpenBSD amd64 disklabel: 148-byte header, sixteen 16-byte entries.
    assert struct.unpack_from('<I', label)[0] == 0x82564557
    result = {}
    for letter in ('a', 'b', 'd'):
        size, start = struct.unpack_from('<II', label, 148 + (ord(letter)-97)*16)
        result[letter] = (start, size)
    return result

def slice_data(image, letter):
    start, size = parts(image)[letter]
    with image.open('rb') as f:
        f.seek(start*512)
        return f.read(size*512)

with tempfile.TemporaryDirectory(prefix='pm-disklabel-ffs-') as tmp:
    w = Path(tmp)
    content = w/'content'; content.mkdir()
    (content/'payload').write_bytes(os.urandom(1048576))
    os.link(content/'payload', content/'hardlink')
    os.symlink('payload', content/'link')
    for version in (1, 2):
        image = w/'disk.img'; fs = w/'ffs.img'
        with image.open('wb') as f: f.truncate(512*1048576)
        run(str(root/'tests/disklabel_move_plan'), 'seed', str(image))
        run('/usr/sbin/makefs', '-t', 'ffs', '-o', f'version={version}',
            '-s', str(64*1048576), str(fs), str(content))
        original = fs.read_bytes() + bytes(512)
        swap = os.urandom(16*1048576)
        with image.open('r+b') as f:
            f.seek(16*1048576); f.write(original)
            f.seek(128*1048576); f.write(swap)
        original_d = slice_data(image, 'd')
        for dest in (655360, 622592, 655360):
            run(str(root/'tests/test_disklabel_move'), str(image), 'a', str(dest))
            assert parts(image)['a'] == (dest, len(original)//512)
            assert slice_data(image, 'a') == original
            assert slice_data(image, 'b') == swap
            assert slice_data(image, 'd') == original_d
            fs.write_bytes(slice_data(image, 'a'))
            run('/sbin/fsck_ffs', '-fn', str(fs))
        run(str(root/'tests/test_disklabel_move'), str(image), 'b', '270336')
        assert slice_data(image, 'b') == swap
        env = dict(os.environ, PM_SELFTEST_MOVE='1', PM_SELFTEST_ASYNC='1', PM_SELFTEST_CONFIRM='1')
        result = run(str(root/'bin/openbsd-partition-manager'), '--image', str(image), '--self-test', env=env, timeout=180)
        (root/f'tests/out/disklabel-move-image-gui-{version}.log').write_bytes(result)
        for marker in (b'MOVE GUI action enabled', b'MOVE GUI dialog queued destination', b'MOVE GUI APPLY completed', b'MOVE GUI reread confirms destination', b'SELFTEST PASS'):
            assert marker in result, marker
        assert slice_data(image, 'a') == original
        assert slice_data(image, 'b') == swap
        fs.write_bytes(slice_data(image, 'a'))
        run('/sbin/fsck_ffs', '-fn', str(fs))
        print(f'FFS{version} IMAGE MOVE PASS: 100% bytes, fsck, overlaps both directions, swap, GUI APPLY/reread', flush=True)
        fs.unlink()
