# Known faults

These standalone tests use generated audio, a loopback LMS and the imitation
speaker. Run them with the same environment as the complete suite. They are
deliberately outside the passing steps.

## F8 — early Next

Run `python3 tests/fault_f8.py`. Next one second into playback must never stop
the speaker or empty the queue. With the Play acknowledgement held for 1.4 s
to keep the single-row window open, the bridge removed the only row, toggled
crossfade, added a new row and sent SetAVTransportURI, Seek and Play. The
imitation recorded no explicit Stop in this run. The delay is a test stimulus,
not a measured response time.

## Crossfade during ownership

Run `python3 tests/fault_crossfade.py`. The bridge must notice the user enabling
crossfade. It remained enabled without a crossfade diagnostic for three seconds.

## Repeat and shuffle

Run `python3 tests/fault_modes.py`. LMS should follow repeat-all and shuffle
with repeat 2 and shuffle 1. The speaker accepted REPEAT_ALL and then
SHUFFLE_NOREPEAT while both LMS readings remained zero.

## Paused position

The bridge sent a 12000 ms STAT after a paused drag to 12 seconds. LMS 9.1.1
continued to return about 3 seconds to the time query until Play. The
captured-app-paused step checks the packet delivered to LMS and the resumed
clock. The paused CLI discrepancy is still open.
