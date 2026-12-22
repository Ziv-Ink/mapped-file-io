"""Exercise direct creation with occupied names without changing their contents."""
import os
import subprocess
from pathlib import Path
import sys
import tempfile
probe=Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as scratch:
    root=Path(scratch)
    guard=root/"guard.lock"
    guard.touch()
    env=dict(os.environ,MFIO_SIGNAL_LOCK_PATH=str(guard))
    for runtime in ('ASAN','LSAN','MSAN','TSAN'):
        env[runtime+'_OPTIONS']='handle_sigbus=0:halt_on_error=1'
    data=root/'source.bin'
    data.write_bytes(b'12345678')
    backup=root/'saved.bin'
    sentinel=root/'sentinel'
    sentinel.write_bytes(b'preserve me')
    def rejected(label):
        inode=backup.lstat().st_ino
        rc=subprocess.run([str(probe),'collision',str(data)],env=env,cwd=root,timeout=5,capture_output=True)
        assert rc.returncode==0,(label,rc.stderr)
        assert backup.lstat().st_ino==inode
        assert sentinel.read_bytes()==b'preserve me' and data.read_bytes()==b'12345678'
        assert guard.read_bytes()==b'' and not (root/'missing').exists()
        backup.unlink()
        print(label,"PASS")
    for name in (data,guard,sentinel):
        os.link(name,backup)
        rejected('hardlink to '+name.name)
    for name in (data,guard,sentinel,root/'missing'):
        backup.symlink_to(name)
        rejected('symlink to '+name.name)
    backup.mkdir()
    rc = subprocess.run([str(probe), 'collision', str(data)], env=env, cwd=root, timeout=5)
    assert rc.returncode == 0 and backup.is_dir()
    backup.rmdir()
    backup.write_bytes(b'discard this')
    subprocess.run([str(probe), 'confirmed', str(data)], env=env, cwd=root, timeout=5)
    assert backup.read_bytes() == data.read_bytes() == b'B345678'
    print('PASS symlink, hardlink, directory and replace-existing regular file cases')
