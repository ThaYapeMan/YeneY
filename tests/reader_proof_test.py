# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Check the production log contract without using any private file."""
import subprocess
import sys
import tempfile


def check(mode, expected):
    # The measured range excludes 29 leading and 21 trailing bytes.
    with tempfile.TemporaryDirectory() as root:
        lines = subprocess.check_output(['./build/reader-proof-test', root, mode], text=True).splitlines()
    reports = [line for line in lines if 'reader comparison' in line]
    assert reports == [f'yeney: queue reader comparison occurrence=1 first=3 last=66 bytes={64*1548-50} '
                       f'equal={expected}'], lines
    print('PASS', mode, *reports, next(line for line in lines if line.startswith('CPU_us=')))


if __name__ == '__main__':
    if sys.argv[1] == 'correct':
        check('correct', '1')
        check('release', 'unknown')
    else:
        check('corrupt', '0 first_differing_block=35')
