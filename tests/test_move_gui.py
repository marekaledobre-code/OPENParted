import os, struct, subprocess, tempfile
from pathlib import Path
root = Path(__file__).resolve().parent.parent
def run(*args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw).stdout
with tempfile.TemporaryDirectory(prefix='openparted-move-') as tmp:
    w=Path(tmp); fs=w/'ext4'; image=w/'disk.img'; payload=w/'payload'
    payload.write_bytes(os.urandom(1048576))
    with fs.open('wb') as f: f.truncate(24*1048576)
    run('/usr/local/sbin/mke2fs','-q','-F','-t','ext4','-b','4096',str(fs))
    run('/usr/local/sbin/debugfs','-w','-R',f'write {payload} /payload',str(fs))
    original=fs.read_bytes()
    mbr=bytearray(512); mbr[450]=0x83
    struct.pack_into('<II',mbr,454,2048,len(original)//512)
    mbr[510:]=bytes([85,170])
    with image.open('wb') as f:
        f.truncate(64*1048576)
        f.seek(0); f.write(mbr)
        f.seek(1048576); f.write(original)
    env=dict(os.environ,PM_SELFTEST_MOVE='1',PM_SELFTEST_ASYNC='1',PM_SELFTEST_CONFIRM='1')
    result=subprocess.run([str(root/'bin/openbsd-partition-manager'),'--image',str(image),'--self-test'],env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=180)
    (root/'tests/out/move-gui.log').write_bytes(result.stdout)
    assert result.returncode == 0, result.stdout.decode(errors='replace')
    for marker in (b'MOVE GUI dialog queued destination',b'MOVE GUI APPLY completed',b'MOVE GUI reread confirms destination',b'SELFTEST PASS'):
        assert marker in result.stdout, marker
    with image.open('rb') as f:
        mbr=f.read(512); start,size=struct.unpack_from('<II',mbr,454)
        assert start != 2048 and size == len(original)//512
        f.seek(start*512); moved=f.read(size*512)
    assert moved == original
    fs.write_bytes(moved)
    run('/usr/local/sbin/e2fsck','-fn',str(fs))
    run('/usr/local/sbin/debugfs','-R',f'dump /payload {w/"restored"}',str(fs))
    assert (w/'restored').read_bytes() == payload.read_bytes()
    print('MOVE_GUI PASS: dialog, queue, APPLY, reread, all bytes, e2fsck, user file')
