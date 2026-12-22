# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Run the Exact Position scenarios against the bridge and an isolated LMS."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from fixture import ROOT, check_plugin


HERE = Path(__file__).resolve().parent


def scenario(script, media='flac', **settings):
    env = dict(os.environ, YENEY_QUEUE_PACING='off', YENEY_FAKE_WEBSOCKET='1',
               YENEY_POSITION_SOURCE='websocket', YENEY_REAL_LMS_NAV_INVARIANTS='1',
               YENEY_NAV_CASE='S4', YENEY_NAV_MEDIA=media, PYTHONDONTWRITEBYTECODE='1')
    env.pop('YENEY_CONVERTED_JOIN', None)
    env.update(settings)
    subprocess.run([sys.executable, str(HERE / script)], env=env, check=True)


def positions(media='flac', **settings):
    scenario('scenarios.py', media, **settings)


def t1():
    for media in ('flac', 'converted-album'):
        for join in ('default', 'separate', 'exact'):
            settings = {} if join == 'default' else {'YENEY_CONVERTED_JOIN': join}
            print(f'T1 media={media} join={join}', flush=True)
            positions(media, CASE='collision', POSITIONS='12', **settings)


def t2():
    for media in ('flac', 'converted'):
        positions(media)


def t3():
    positions(CASE='relative-collision', POSITIONS='+12')
    positions(CASE='end-collision', POSITIONS='58.95', CAP_SETTLE='1.8')


def t3a():
    positions(QUERY_FAULT='ahead-once', POSITIONS='12')
    positions(CASE='natural-scrub', POSITIONS='12')


def t3b():
    scenario('fixture.py', media='native', EARLY_A='1')


def t3c():
    for later in ('50', '55'):
        scenario('fixture.py', media='native', LATE_B=later)


def t3d():
    positions(POSITIONS='12')
    for fault in ('no-reading', 'mismatch', 'ahead'):
        positions(POSITIONS='12', QUERY_FAULT=fault)


def t3e():
    with tempfile.TemporaryDirectory(prefix='connected-clock-') as work:
        library = Path(work) / 'connected-clock.so'
        subprocess.run(['g++', '-std=c++17', '-O2', '-shared', '-fPIC',
                        str(HERE / 'connected_clock_fixture.cpp'), '-ldl', '-o', str(library)], check=True)
        scenario('matching.py', media='native', CONNECTED_CLOCK_LIBRARY=str(library),
                 CONNECTED_CLOCK_CONTROL=str(Path(work) / 'control'))


def t4():
    with tempfile.TemporaryDirectory(prefix='fallback-commands-') as work:
        settings = {'POSITIONS': '12', 'FALLBACK_BASELINE': str(Path(work) / 'commands.json')}
        binary = Path(work) / 'without-connected-report'
        subprocess.run(['g++', '-std=c++17', '-O2', '-pthread', '-I', str(ROOT / 'src'), '-I', str(ROOT / 'build'), '-I', str(ROOT),
                        str(HERE / 'without_connected_report.cpp'), '-o', str(binary)], check=True)
        positions(CASE='fallback-baseline', QUERY_FAULT='baseline', **settings)
        positions(QUERY_FAULT='unanswered', WITHOUT_CONNECTED_REPORT=str(binary), **settings)
        for fault in ('unopened', 'another-song', 'no-reading',
                      'mismatch', 'invalid-start', 'ahead', 'invalid-format'):
            positions(QUERY_FAULT=fault, **settings)
        positions(QUERY_FAULT='unsupported', PLUGIN_FAULT='runtime', **settings)



def t5():
    scenario('worst_moment.py', media='converted')


def t6():
    positions('native', CASE='absent')


def t7():
    positions('native', CASE='restart')
    positions(PLUGIN_FAULT='Slim::Player::Client::streamStartTimestamp', POSITIONS='12')


def t8():
    positions(PLUGIN_FAULT='version:10.0.0', POSITIONS='12')


if __name__ == '__main__':
    cases = {test.__name__: test for test in (t1, t2, t3, t3a, t3b, t3c, t3d, t3e, t4, t5, t6, t7, t8)}
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', choices=cases)
    check_plugin()
    cases[parser.parse_args().case]()
