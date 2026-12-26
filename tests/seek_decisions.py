# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Count decisions across the whole observation, including fallback reconciliation."""


def assert_moves(base, expected):
    # A missing occurrence and a duplicate could otherwise cancel in the total.
    lines = [line for line in (base/'bridge.log').read_text().splitlines()
             if 'queue window seek ' in line]
    assert len(lines) == len(expected), (expected, lines)
    seen = set()
    for line, (target, result) in zip(lines, expected):
        fields = dict(word.split('=', 1) for word in line.split() if '=' in word)
        occurrence = int(fields['occurrence'])
        assert occurrence > 0 and occurrence not in seen, lines
        seen.add(occurrence)
        assert int(fields['position_ms']) == round(1000 * target), (target, line)
        assert fields['result'] == result and fields['reason'], line
