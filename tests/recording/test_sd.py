"""No block devices, mounts or privileged writes. Test a disposable empty directory."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp).resolve()
    archive = root / 'recordings'
    archive.mkdir(mode=0o700)
    env = dict(PATH=os.environ['PATH'], CAMERA_STORAGE='sd',
               CAMERA_RETENTION_ROOT=str(archive),
               CAMERA_SD_UUID='11111111-2222-3333-4444-555555555555')

    def check(text, *, probe=False, unset='', valid=False, **changes):
        p = subprocess.run([sys.argv[1], '--probe' if probe else '--config', root, unset],
                           env=dict(env, **changes), capture_output=True, text=True, timeout=5)
        assert p.returncode == (0 if valid else 1) and text in p.stdout + p.stderr, p
        assert not list(archive.iterdir())

    check('mount=unchecked', valid=True)
    check('high_mib=4096 low_mib=2048', valid=True, CAMERA_MAX_MIB='4096', CAMERA_TARGET_MIB='2048')
    check('SD rejected', probe=True)
    check('missing lowercase', CAMERA_SD_UUID='')
    check('missing lowercase', CAMERA_SD_UUID='A' * 36)
    check('UnsetEnvironment', unset='CAMERA_ROOT CAMERA_SD_UUID FRAME_METRICS')
    check('watermarks', CAMERA_MAX_MIB='768')
    check('SD rejected', CAMERA_STORAGE='local')
    check('SD rejected', CAMERA_STORAGE='emmc', CAMERA_SD_UUID='')
    check('private CAMERA_RETENTION_ROOT', CAMERA_RETENTION_ROOT=str(root))
    archive.rename(root / 'other')
    archive.symlink_to(root / 'other', target_is_directory=True)
    check('SD rejected')
    print('PASS managed SD config, unset, UUID, missing card, symlink and no fallback writes')
