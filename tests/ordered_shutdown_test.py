"""Signal each live client after the loopback LMS handshake."""
from queue_binary_test import Binary

for mode in ('stream', 'queue'):
    bridge = Binary(mode=mode, rates=())
    bridge.close()
    lines = (bridge.base / 'bridge.log').read_text().splitlines()
    assert lines.count('yeney: main joined player') == 1, mode
    print('PASS ordered shutdown', mode)

# Signal while the request worker owns a second source download.
from hires_move_test import run
run("shutdown")

# Signal while the restarted file writer is waiting for its own download.
from hires_lms_move_test import run as move
move(case='shutdown')
print('PASS ordered shutdown during native production')
