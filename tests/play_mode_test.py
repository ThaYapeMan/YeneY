# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise optional settings and missing answers through the queue worker."""
from queue_binary_test import Binary


def replies(case):
    # Drop a write before or after application, or refuse a setting explicitly.
    def configure(s):
        s.play_mode = 'SHUFFLE'
        lost = []

        def before(action, args):
            if case == action:
                return {}, '402'
            if action == 'SetPlayMode' and case == 'missed' and not lost:
                return {}, None

        def drop(action, args):
            if action != 'SetPlayMode' or lost or case not in ('missed', 'applied', 'release'):
                return False
            if case == 'release' and args['NewPlayMode'] == 'NORMAL':
                return False
            lost.append(action)
            return True

        s.before_action, s.drop_reply = before, drop

    h = Binary(rates=(44100,), configure_speaker=configure, grouped=True)
    s = h.sonos
    try:
        h.until(lambda: h.packets('STMs'))
        assert s.transport_state == 'PLAYING'
        if case.startswith(('Get', 'Set')):
            assert s.play_mode == 'SHUFFLE'
            text = (h.base/'bridge.log').read_text()
            assert text.count('action=' + case + ' HTTP=500') == 1
        else:
            assert s.play_mode == 'NORMAL'
    finally:
        h.close()
    check_requests(case, s)


def check_requests(case, s):
    # A missing answer always needs a settings read before a possible retry.
    names = [r[0] for r in s.requests]
    assert s.play_mode == 'SHUFFLE'
    if case.startswith(('Get', 'Set')):
        assert names.count(case) == 1
    else:
        modes = [r[1]['NewPlayMode'] for r in s.actions('SetPlayMode')]
        assert modes == ['NORMAL'] * (2 if case == 'missed' else 1) + ['SHUFFLE'], modes
        index = names.index('SetPlayMode') if case != 'release' else len(names)-1-names[::-1].index('SetPlayMode')
        assert names[index+1] == 'GetTransportSettings', names
    print('PASS play mode', case, flush=True)


if __name__ == '__main__':
    for scenario in ('GetTransportSettings', 'SetPlayMode', 'missed', 'applied', 'release'):
        replies(scenario)
