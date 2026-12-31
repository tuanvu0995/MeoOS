"""Symbolic links for tests. The system creates none, so they are planted on the disk of a stopped machine
with the senfs tool, which is built here with the host compiler."""
import os
import shutil
import subprocess

_SENFS = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'senfs')


def plant(vm, into, links, files=()):
    """Stop the machine, put symlinks {path: target} and files {path: text, or bytes of a program} into the folder `into` of its
    disk (missing folders are made; paths are relative to `into`), and boot it again."""
    stage = os.path.join(vm.outdir, 'plant')
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(stage)
    for name, text in dict(files).items():
        path = os.path.join(stage, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb' if isinstance(text, bytes) else 'w') as f:
            f.write(text)
        if isinstance(text, bytes):                 # a program
            os.chmod(path, 0o755)
    for name, target in links.items():
        path = os.path.join(stage, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        os.symlink(target, path)
    vm.sh('mkdir -p %s' % into, ok=True)    # a new system has no /data/apps before the first installed app
    vm.sh('sync', ok=True)
    vm.stop()
    subprocess.run(['make', '-s', '-C', _SENFS, 'BUILD=build', 'tool'], check=True)    # not the image's BUILD
    subprocess.run([os.path.join(_SENFS, 'build', 'senfs'), 'put', '-r', vm.disk, stage, into], check=True,
                   stdout=subprocess.DEVNULL)
    vm.boot_again()
