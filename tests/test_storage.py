# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Standalone real-LMS runs also clean up setup failures and rotate five successful attempts."""
import atexit
import os
from pathlib import Path
import shutil
import signal
import tempfile
import time


_successful = set()


def succeeded(root):
    """Call after verification and teardown. Early exits default to retention."""
    _successful.add(root)


def workspace(name):
    root=Path(tempfile.mkdtemp(prefix='yeney-'+name+'-',dir=(os.environ.get('TMPDIR') or '/var/tmp')))
    def finish():
        base = Path(os.environ.get('YENEY_TEST_CACHE', Path.home()/'.cache/yeney-test'))
        passed = root in _successful
        cache = base / ('runs' if passed else 'failed')
        cache.mkdir(parents=True,exist_ok=True)
        dest = Path(tempfile.mkdtemp(prefix=name+'-'+time.strftime('%Y%m%d-%H%M%S')+'-', dir=cache))
        try:
            for path in root.rglob('*'):
                if path.is_file() and path.suffix in ('.log','.json','.txt','.md','.tsv'):
                    target=dest/path.relative_to(root);target.parent.mkdir(parents=True,exist_ok=True)
                    shutil.copyfile(path,target)
        finally:
            shutil.rmtree(root)
        if not passed:
            return
        for old in sorted(cache.iterdir(),key=lambda p:p.stat().st_mtime,reverse=True)[5:]:
            if old.is_dir() and str(old.resolve())!=os.environ.get('YENEY_ACTIVE_TEST_RUN'):
                shutil.rmtree(old)
    atexit.register(finish)
    def interrupted(number,frame):raise SystemExit(128+number)
    for sig in (signal.SIGTERM,signal.SIGHUP):signal.signal(sig,interrupted)
    return root
