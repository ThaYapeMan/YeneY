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

## LMS shuffle during playback

- Above 500 tracks the capped queue can retain the prior order until the next move.
- A podcast split across rows keeps the segment editor and can retain the old order.
- A playlist with remote tracks keeps its existing source boundaries and can lag LMS shuffle.

## Paused position

The bridge sent a 12000 ms STAT after a paused drag to 12 seconds. LMS 9.1.1
continued to return about 3 seconds to the time query until Play. The
captured-app-paused step checks the packet delivered to LMS and the resumed
clock. Install [YeneY Link](../README.md#yeney-link-optional-lms-plugin) to
update the paused clock immediately for a single player. Without it, or in a
sync group, the discrepancy remains until Play.

## Timing and navigation findings from repeated tests

The following observations use bridge 42275a4 and core ed8742d. Counts
refer to twenty attempts in each condition. The underlying causes remain
open where the event history cannot distinguish a test race from a product
fault.

* **Disconnect diagnostic**. Three isolated reach-websocket-journal attempts
  logged timeout after 16,618 bytes and zero backpressure retries when the
  client closed. The journal must distinguish peer closure from timeout.
  In src/wav_writer.cpp, serveRow classifies a failed send by errno, even
  when the peer check ended the loop before a send. A stale EAGAIN is a
  possible cause. All twenty loaded attempts passed.
* **Early stop**. In one isolated playlist-end attempt the bridge sent STMu
  after an early stop at five seconds in the second row. Only a natural end
  should drain the playlist. The test received the explicit stop too.
* **Pressure navigation**. In t0003 an isolated move timed out at Q4 after
  index four paired and a lazy GET selected evicted index three. A loaded
  run missed Q4 pairing. Three more loaded runs exceeded the album or audible
  latency requirement. One loaded t0001 run missed the renderer target.
  The selected row must remain the requested row and pair before the deadline.
* **Navigation soak**. Two loaded t0007 runs timed out settling controller
  navigation at seed 271828. Another missed a seek at seed 1729. No isolated
  attempt failed. The original deadlines apply when run alone.
* **Core rebuffering**. One isolated t0149 run timed out waiting for STMr
  in queue_underrun_test.py after the held source resumed. One loaded run
  observed STMo in fake_lms.py during a buffered start or manual change.
  Neither event sequence satisfies the core's existing assertions.
* **Source release**. One loaded t0053 run received STMn for a short 96 kHz
  ALAC source but the queue did not return to the original rows within the
  deadline. The log shows removal, a source-short fault and Stop.

## Release during sustained observation loss

In a seeded five-minute imitation run with 30% unanswered reads (seed 47),
Stop was applied after 1.763 s. Continuing the loss during row removal left
two stopped rows at 30 s. The next ownership check lost GetZoneGroupState,
then repeated GetMediaInfo and GetPositionInfo answers. A partial exchange
can keep proving speaker life without completing the snapshot required for
safe removal. The silence rule cannot bound that delay.

## Requests while release waits for speaker identity

On 8cc2ce2, five real stop-and-clear trials with five seconds of missing
control replies each produced two unknown-row HTTP 404 responses. The first
came about 0.4 s after the outage began. The GetMediaInfo check delayed
the first Stop until roughly 5.1 s. All five cleared the old address.
The response for an unknown row remains 404.

The same build also saw an external speaker stop during a minute with
30% packet loss including audio, a natural boundary and an LMS move.
An answered stop is distinct from an unanswered read. The relative roles
of packet loss, buffering and the move remain undetermined.
