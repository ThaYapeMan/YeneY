# CLAUDE.md

## What this is

Registers Sonos speakers as LMS players; synchronised playback with other LMS players is not yet accurate. Not an LMS plugin — a standalone program using yeney-core with a Sonos network sink.

## Build environment

The WSL2 repository checkout is the development environment. Build locally with `make` and run automated tests with `make test`. The Makefile builds the core and project-owned bridge with current compilers.

LXC 113 (192.168.178.31) is deployment only. Agents must never SSH to it or deploy there. After the agent commits and pushes, the user runs `git pull && git submodule update --init --recursive && make && sudo make install` on the deployment target. The installer restarts the configured room services listed in `/etc/yeney/rooms`.

## Submodules

- `third_party/yeney-core` is the player implementation; its recursive Apple ALAC module must be initialized.
- Never rewrite published history or discard uncommitted submodule work. Commit and push intentional submodule changes before updating their pins.

## UPnP layer

YeneY is the only backend. `YENEY_UPNP=yeney` and `own` are accepted; other values warn and continue with YeneY. Keep HTTP Server constants, wire fixtures, URLs, transport ordering and timing unchanged unless the task explicitly requires a change. Queue item URLs use `/yeney/q/<session>/<epoch>/<revision>/<item>.wav`; the Sonos app blanks rows for the old `/music/queue.wav` query shape. Live/stream URLs are unchanged. The encoded buffer capacity is in packets, not bytes.

## Our modifications

- **LMS identity**. The player type is always exactly `yeney`. The model and version texts contain no commas.

- **Podcast metadata**: `src/podcast_settings.h` resolves environment, room config, global config and defaults (`YENEY_PODCAST_TITLE_PLAIN=yes`, `YENEY_PODCAST_ARTIST_SHOW=yes`, `YENEY_PODCAST_ALBUM_PUBLISHER=no`). The bounded matching feed/menu lookup handles plain native titles and decorated feed names, resolves formatted by/from splits against episode/menu data, and caches title, podcast and publisher; incomplete cache entries trigger a fresh lookup. Step/reason diagnostics omit URLs and tokens. Own LMS fields win. Disabled or unknown fields are sent as empty elements; a Sonos discards DIDL without upnp:album. Sanitised logs/status match the sent values, without LMS display mutation. Direct starts work without systemd.

- **Track metadata**: LMS CLI (port 9090) is queried for title, artist, album and artwork at stream start. `YENEY_TITLE_FORMAT=artist-title|title` formats the stream-path sent title only (default artist-title), because radio-type DIDL shows only the title. Queue musicTrack items always send the plain sanitised LMS title (empty stays empty), with separate artist/album fields; keep the sent-title log and cached renderer title consistent with DIDL. Continuous-stream status alone follows confirmed LMS track changes (title and duration) without rewriting DIDL. `tools/meta-variant.py` is an owner-run device diagnostic.
- **MAC address**: sent raw, not URL-encoded. URL-encoding causes LMS to silently fail to match the player.
- **Artwork URL**: local, non-remote tracks keep `http://<lms>:9000/music/<id>/cover.jpg` because LMS does not include `artwork_url` for them. Remote tracks use `artwork_url` after exactly one CLI decode: relative paths are prefixed with `http://<lms>:9000`, including existing `/imageproxy/` paths without decoding their inner escapes. Absolute HTTP/HTTPS artwork is percent-encoded through the LMS `/imageproxy/<URL>/image.jpg` endpoint. Missing remote artwork omits `albumArtURI`. Both modes use `src/lms_artwork.h`; DIDL XML-escapes the resolved URL.
- **Player name**: the true name is always `<room> (Sonos)` (e.g. `Study (Sonos)`), with unchanged room and MAC identity. The display name alone is sent as the SlimProto player name. `--show-sonos-suffix=yes|no` overrides per-room `YENEY_SHOW_SONOS_SUFFIX`, then the global key of that name in `/etc/yeney/config` (`YENEY_CONFIG` override), then default `yes`. Invalid values warn once and use yes. All sources work without systemd. LMS renames last until the next restart; SETD reapplies the configured display name. Logs/status retain the true name; status also publishes display_name and mac. Tools identify by status MAC, never display name.

## Rejected approaches

**ICY/Shoutcast in-band metadata** — 28 September device probes show that the CurrentURI scheme selects the client: `http://` does not request ICY and plays FLAC; `x-rincon-mp3radio://` requests ICY for MP3 and FLAC but cannot play FLAC. Keep the bridge's HTTP CurrentURI with radio `audio/flac` protocolInfo. MP3 ICY StreamTitle reaches streamContent, but the current app still shows only the title. See README for details.

## Diagnostics

The program line-buffers stdout, including under systemd. Use `journalctl` for transport/stream logs and `ss -tnp` for connection state. See `docs/DEVICE-VERIFICATION.md` for the physical-device acceptance checks.

## Pitfalls

- Never pass `--server=<ip>:9000`; port 9000 is the web interface. Pass `--server=<ip>` only — slimproto is found on port 3483.

## Conventions

- All documentation and commit messages in English.
- Metric (SI) units only, in code comments, documentation, logs and reports:
  metres, millimetres, kilograms, °C. Never imperial units.
- Always push after committing.

- Runtime state, settings and logging must also work when the binary runs directly,
  without systemd, for a future LMS plugin. No systemd-only runtime dependencies.

## Per-room volume

`YENEY_LMS_VOLUME=off|speaker` defaults to off. `--lms-volume` overrides the
process environment, which overrides `room.<name>.lms_volume` in the global
config. `YENEY_VOLUME_MAX` / `room.<name>.volume_max` caps writes (default 100).
`src/volume_control.h/.cpp` owns settings and debounce/echo state;
`src/volume_worker.h` performs bounded reads and speaker writes outside the audio
and relay workers. All LMS mutations still pass `roomLmsCommand`.
Read exact LMS mixer percentages; never infer them from audg or scale PCM.
Coordinators use GroupRenderingControl; standalone/member rooms use their own
RenderingControl. Off mode preserves existing network behavior. The private
LMS 9.1.1 rendered Audio settings test proves native digitalVolumeControl is
not exposed for Model=yeney (HasDigitalOut defaults to 0). Never set that pref.
Status and global configuration work without systemd.

LMS's mixer volume command implicitly unmutes; mute/unmute also complete a
server-side fade. Reverse control preserves the app's mute state and waits
400 ms for a mute transition before setting its new level, so a late fade
callback cannot undo that level. The real LMS volume test exercises this.

## Sonos static queue mirror

See [the temporary navigation shadow](docs/navigation-shadow.md) for passive verdicts and log counters.
The retained WAV's frame zero corresponds to the known content position of its
from-start production. For a trimmed ALAC file this can be source frame 113.
An interior attach uses `landed_out - wavOrigin + warmup_out`.
Discard the converted producer's first `warmup_out` output frames, retaining the
from-start WAV's settled samples, then verify all 4096 overlap frames. The renderer and retained WAV use
WAV-relative coordinates; content positions use output coordinates for converted content.
Verify the full 4096-frame overlap before exposing an interior attach. Keep exact
PCM comparison, including ReplayGain. A mismatch creates a fresh producer item;
it does not mutate or cancel the retained WAV. Diagnostics include the first
differing WAV frame, landed source frame, WAV origin, and both wire gains.

| Source | LMS seek decision |
| --- | --- |
| Native unconverted ALAC, FLAC, PCM with known landing and available prefix | in-item |
| Converted hi-res to 44.1/48 kHz, factor-aligned known landing and known retained WAV origin and prefix covering warm-up plus 4096 frames | in-item after warm-up |
| Converted unknown/non-factor-aligned landing | fallback: landed-frame-unknown |
| AAC / MP3 with unprovable landing | fallback: landed-frame-unknown |
| Exact overlap mismatch | fallback: landed-pcm-mismatch |
| Unavailable verification bytes | fallback: verification-short-read |
| Prefix does not cover the landing and full overlap | fallback: prefix-unavailable |

Queue URLs are path only: `/yeney/q/<session>/<epoch>/<revision>/<item>.wav`, including lazy and continuation items. Session path segments are masked in logs/status. The old query route is removed because assets and sessions are process-local and cannot survive restart.

The queue mirrors the finite LMS playlist in order, with ordinal i mapped to
LMS index i-1, up to `YENEY_QUEUE_ROWS` (default 500). Configuration precedence
is environment, `room.<name>.YENEY_QUEUE_ROWS`, global `YENEY_QUEUE_ROWS`, default.
Every occurrence has a stable token and a lazy deferred full-length route.
DIDL uses LMS metadata and duration; size and sampleFrequency are omitted until
production. Continuous sources keep the stream path.

YeneY mirrors and plays up to 500 tracks by default. `YENEY_QUEUE_ROWS`
can lower this limit to 1–499. Values above 500 log one startup warning
and use 500. A longer playlist stops after the last mirrored track. Starting
or jumping beyond the limit stops playback. Repeat is unsupported for longer
playlists.

Build the mirror once per playlist generation. Enqueue the current item and
start playback before adding the rest in batches of at most 16 using
AddMultipleURIsToQueue. A definitive unsupported/invalid-action SOAP fault
selects AddURIToQueue fallback and is logged once. Each batch is verified with
Browse/UpdateID fencing. A generation change may rebuild the owned queue and
logs its edit count.

Ordinary LMS navigation uses one TRACK_NR Seek and Play only when needed;
app navigation uses the existing index-keyed arbiter and one playlist index
command. Self-originated TRACK_NR feedback is fenced with LMS index and
occurrence token. In-item seeks, speaker rewinds and natural transitions retain
the existing byte-verification and serialized outbox rules, I1-I6 below.
Navigation preserves queue rows. Deferred PCM requests activate through the
existing lazy/pairing path; HEAD and invalid/header-only probes do not select.

Retention is an audio cache policy: keep the playing and next playlist
parents protected, with the existing 256 MiB local / 8 GiB finite-remote quotas.
Prefer to retain the following two parents. Their history can be evicted
when ordinary eviction cannot make room.
Played audio may be evicted without removing a row. A later selection reproduces
it through the lazy route with `decision=re-produced reason=evicted`; store
eviction is distinct from a source fault. Continuations retain parent identity.

Round 1 permits a seek fallback whose retained WAV cannot serve the landing to
replace that row through the existing fenced add/remove path. Log each use as
`window replace ordinal=N reason=seek-partial edits=2`. A partial cannot be
rebound under its immutable URI to a frame-zero full WAV: before history can
select it, publish a distinct deferred frame-zero history route. B1/B2/F3 retain
their PCM, command and switch checks. Round 2 removes this temporary exception
with sparse full-length items and defines beyond-cap policy. Later work adds
playlist diffs and SaveQueue takeover/restore. See
`docs/designs/sonos-full-queue.md` for measurements and acceptance status.

## Finite remote queue items

Read-only LMS `status` requests include duration (`d`) and live edge (`V`).
Local files retain their exact promises. A remote item with a finite positive
LMS duration and no live marker (`live_edge` absent or negative) selects relay
with `reason=remote-finite`; live/unknown-duration sources retain stream.
The remote promise preserves LMS's positive duration as a safe larger bound;
the pre-start status time can belong to the preceding run and is never subtracted.
Native LMS 9.1.1 podcast continue reports a full duration and absolute time;
keeping the full bound also handles a provider reporting remaining duration. `remoteMarginSeconds` is 5;
header, Content-Length and DIDL derive from the same declared frame count.

`PromiseKind::UpperBound` is distinct from exact local publication: short EOF
finishes normally without padding or LengthFault. Range at/beyond a short EOF
still announces the declared 206 range and closes with no body. Overflow is
spooled into ordered continuations with the same metadata, inserted after their
parent segments before the following LMS item. Publish an exact remainder as soon as the producer end resolves, or a generous upper bound at the ten-second prefetch deadline; log the remaining lead. Ordinary continuation transitions never produce
another LMS start and use parent-relative positions. Estimated episode segments
are retained together; default quota becomes 8 GiB, explicit quotas take priority.
No runtime feature depends on systemd.

A continuation uses the exact remaining frame count when the producer's end
resolves before the ten-second deadline. Existing published promises stay immutable;
unpublished overflow stays in the compressed spool until the end is resolved or ten seconds remain before the preceding segment ends. Exact completion publishes one exact remainder; the deadline publishes overflow produced so far plus the parent full duration, capped by room quota and WAV limits. Only exceeding that generous bound creates another segment.

Cached resume from a continuation matches the parent LMS producer, retains the
same queue assets, and reanchors the existing cached-start handshake to that
parent. It does not turn the continuation into another LMS track.

Permanent stdout diagnostics (default on) are `queue promise`, `queue HTTP`,
`queue continuation` and `queue end decision`. They omit source URLs and HTTP
session tokens. HTTP summaries include method, numeric Range, response length,
produced/served bytes and termination. TRANSITIONING is never completion.
Finite remote STMd waits for producer completion and the played episode frame
count, including continuations; local decode-ahead behavior is unchanged.
A native remote pause may flush LMS streaming while mode remains pause. Verify
same source and pause mode before retaining the queue/spool; explicit stop still
releases. The existing verified cached-start handshake handles resumed runs.

Finite remote encoded input uses an unlinked disk FIFO in the existing room
store, instead of the ordinary 256 KiB RAM FIFO. Its advertised capacity is real,
bounded by half the room quota and the 32-bit STAT limit; actual encoded file
bytes share quota accounting with PCM. HTTP reception continues during pause;
ordinary p/u resumes the original unfinished decoder. Local/stream input remains
the same RAM ring. A read-only clock acknowledgement precedes the finite remote
pause mutation so LMS saves the speaker's position. A verified native q+s cache
echo may temporarily expose new seek offset plus old-run STAT time; verify that
clock equation explicitly, without widening the existing seek tolerance.

Finite WAV HTTP sends distinguish receiver backpressure from EOF. Retry only
transient send errors, preserving the exact accepted-byte offset from the socket
counter; stop on peer close, cancellation or a real send error. Keep the existing
500 ms socket deadline. HTTP summaries include backpressure retry counts.

Native Podcast can store a player-formatted title while omitting artist/album
fields. For a cold formatted title, `src/podcast_title.h` resolves the canonical
title through the matching read-only podcast feed menu within a bounded metadata
request budget. Cached canonical titles are keyed by source URL, excluding native
bookmark markers. Tests use loopback LMS only; owner gateway reads are separate
manual diagnostics and must never be added to `make test`.

At the ten-second deadline, an unfinished producer gets its upper-bound fallback
even if no overflow is available yet. If the real source ends inside the parent
bound, the unused fallback closes at real EOF without padding, another LMS start
or a jump in the episode clock. Further items require an exceeded fallback bound.

### Podcast field matching (PODCAST-05)

The 30 October owner gateway returns plain America episode titles, so requiring
` by ` / ` from ` before browsing rejects them. The Plus menu decoration also
must not become the inferred podcast name. Match the known episode first; for
formatted LMS titles, keep its publisher and podcast text, using menu names
with ` | …` decorations removed to choose among delimiter splits. Names can
contain ` by ` and ` from `. Plain titles use the matched feed name; an absent
publisher stays empty. Multiple episode matches or splits remain unresolved.
The two-second total lookup budget is unchanged. Incomplete cached fields cause
a fresh lookup; canonical title alone is insufficient.

Send the `queue podcast metadata step=` journal/stdout line with the next
report. It names feed/episode matching, lookup timeout or CLI failure, cache hit
without podcast fields, or ambiguous split and candidate names. Include title,
feed menu name and settings; omit source URLs, tokens and descriptions.

## Navigation invariants

- I1: Every live Sonos PCM request has an owned producer selection. The room
  worker's serialized arbiter keys selections by LMS index; lazy activation
  and speaker navigation share it. Bind an already selected index, join its
  existing selection, or own exactly one selection command. Drain live WAV
  declarations in arrival order before advancing LMS's single producer.
  A selection for another index cannot silently discard a request.
- I2: Empty or short snapshots of the known playlist during navigation, restart or window edits are
  stale evidence until LMS confirms them. For an overlapping replacement, a new LMS playback start
  must expose a changed playlist revision, and a fresh read must agree on the revision, index and
  ordered entries. Disjoint replacements require two matching reads. Space confirmation retries
  by at least 250 ms, defer them if four reads already occurred in the past second, and stop them
  after one second. If a start cannot be confirmed, retain the last confirmed window and wait for
  the next LMS request. Clearing requires a fresh empty read
  and no navigation or edit in flight; genuine user clear still stops.
- I3: A valid frame-zero target from the same source is always paired, including
  unfinished decode-ahead and previous selections of the same index. The fresh
  producer continues the existing immutable WAV and binds its clock to that URI.
  Re-production is only for audio that cannot serve the request (seek partial,
  source mismatch or unusable incomplete audio), and is produced before the
  single speaker switch. Seek-partial history uses a deferred frame-zero route;
  it never serves its old seek position on Back. Pairing failure must not stop
  the room or drop HTTP. Each navigation logs paired or re-produced with a reason.
  For converted followers, `separate` produces the same frame-zero PCM
  regardless of predecessor or successor. In `exact`, inherited history and
  phase can cause PCM verification to reject a fresh rendition.

- I4: A seek never replaces a queue row whose immutable WAV holds the seek point.
  The renderer seeks inside that WAV; the new LMS producer attaches at its true
  landed frame (content_frame), never at origin_ms. A partial item is produced
  only when the landed frame is unknown or the produced prefix does not reach
  it, and the reason is logged.
- I5: LMS keeps a seek start offset that STAT cannot rewind below. An
  app-originated position below that offset issues exactly one reason-checked
  `time` command; LMS's restarted producer attaches in-item and the renderer
  is never seeked or played again for that echo: decide by the same index-keyed
  Selection and its speaker-rewind reason, regardless of elapsed position.
  Every other app position change is zero-command. The 500 ms tolerance for
  other seek reconciliation remains unchanged.

- I6: The queue worker never terminates the process on data. Pairing, attach and
  verification failures are logged decisions that take the fallback path with
  one speaker switch; the HTTP reader of the retained item is retired by that
  switch, not cancelled by the failure. A genuine worker fault releases the
  room and stops it; it never aborts the process.

## Decisions — SEEK-01c (2026-11-11)

Stopped under the task's core-landing exception. Native ALAC from the private
M4A seek response reports source frame 0, but its first 4096 frames exactly
match original source frame 1822720. ReplayGain is 39424 on both productions.
The 96→48 bridge path falls back with `landed-frame-unknown`; no claim of
private-media in-item acceptance or worker exception safety is made. Core and
pin remain `9fba26f`. See [byte evidence and source-type observations](docs/research/seek-01c-landed-frame.md).
R1, I6 enforcement and the expanded gates remain pending after this explicit
stop condition; this commit is not a device fix.

## Decisions — SEEK-01d (2026-11-11)

Pin core a9ab672 without modifying it. Native ALAC tests explicitly configure
LMS native ALAC output; otherwise LMS can silently transcode ALAC to FLAC.
Keep the disposable tracks tagged as ALAC and provide native alcx/mp4 profiles;
assert every ALAC-variant wire start uses codec l. Load these own configuration
files through a configuration-only extension in the disposable instance cache;
LMS does not load them from prefsdir. Use the production 256 MiB quota for the
61-second ALAC windows. Generic MP4 classification
after decode-ahead otherwise selects a slow FLAC seek transcode.
Use disposable database ReplayGain (-4.4 dB, peak 1) and player mode 1.
Generated fixtures remain public and deterministic; private tracks are symlinked
and read in place. Run the loopback gates serially because they share ports.
A source length fault is recorded on its item and no longer rethrown by waitIdle.
Programming faults stop the storage worker and are observed by the room worker,
which releases the room through its existing roomFault path.

Rate-converted origins were already unknown on the baseline. Preserve observed
passing conversion baselines as regression evidence; do not manufacture a red
solely to satisfy a before/after label.

The ALAC soak checks known frame zero through the codec-independent
`queue production` diagnostic and advances its fake clock to one second before
the actual track end. This preserves the original 23-second stimulus for the
24-second WAV/FLAC tracks and supports the required 61-second ALAC fixtures.

## Decisions — SEEK-02 (2026-11-12)

The content-position callback forwards output landing and FIR settling bound
through QueuePathSink before its deferred boundary. Interior pairing requires
`landed_out - wavOrigin + warmup_out + 4096` produced frames. Settling PCM is
kept only until verification completes, so a mismatch fallback still has its
complete original seek production. STAT and committed producer frame budgets
subtract the landing offset before settling, not the later verification offset.
The renderer still seeks to the requested WAV time.

Rewind authority is the existing index-keyed Selection with matching occurrence
token and rewind target. No persistent boolean guard is added. An unchanged
verified retained row needs no topology read at producer admission, no admission
Browse and no WindowEdits Browse chain; actual edits retain their fences.
The fake advances from a monotonic clock while PLAYING for navigation gates,
freezes while paused, and adds 600 ms per relevant SOAP response during rewinds.
Public generated fixtures cover native 44.1 plus four conversion pairs in both
codecs; private media is read in place. Owner devices are never contacted.

With the advancing fake, natural-boundary stimuli wait for the current producer
to finish, move within the normal prefetch lead, and prepare the next producer
before moving to the last second.
The fake keeps advancing throughout; the existing readiness deadlines remain
unchanged. Moving first could carry it beyond EOF during the readiness wait.

Interior attachment also requires the original retained WAV's known content
origin. Follow the existing pairedFrom chain; a later frame-zero alias with a
known producer landing cannot establish an unknown original WAV coordinate.
Use landed-frame-unknown fallback when that coordinate cannot be proved.

## Decisions — FULLQ-01 resolved by FULLQ-01b (2026-11-12)

The owner permits the existing single-row seek-partial replacement and deferred
frame-zero history route for round 1. This resolves the representation stop
recorded in [FULLQ-01](docs/research/fullq-01-stop.md). Restore the two reverted
model/batch commits and saved experiment; preserve immutable WAV promises and
B1/B2/F3. Core and pin stay `9d5aa42`. Sparse full-length items remain round 2.


## Decisions — FULLQ-01c acceptance status

The acceptance fake uses the device profile: 30 ms SOAP, 400 ms transport
transition and 50 ms GENA echo, calibrated from the owner's 12 November Study
journal. The 600 ms profile is an optional stress test, not device acceptance.

Static-mirror SOAP contract, measured from the trigger to first audible PCM:
- LMS Next (including last to first), Previous and jump: one `Seek TRACK_NR`; add `Play`
  only when playback is not already running. No Browse, topology read or edits.
- Speaker repeat or wrap sends no renderer commands. With repeat off,
  preserve the ordinary playlist-end decision.
- App Next, Back and row tap: no SOAP writes; exactly one LMS `playlist index`.
- In-item LMS seek: one `Seek REL_TIME`, no queue edits.
- Cold ownership: one fresh topology read, reused within the owned sequence;
  GENA group changes revoke permission before writes. Backup verification and
  real-edit fences remain. Backup retention runs after Play, outside admission.

Q8 is resolved: a partial seek followed by Next swaps the same row exactly
twice, full → suffix → frame-zero history, each with
`window replace … reason=seek-partial edits=2`. No other row replacements are
allowed. This is the only navigation path with row edits until sparse items
land. B1/B2/F3 and immutable WAV resources remain unchanged.

FLAC passes the device timing matrix. Tail-moov ALAC and raw WAV still miss
latency deadlines with core pin `9d5aa42`; the assertions remain enabled.
Faststart ALAC removes the metadata-at-EOF delay without changing PCM. FULLQ-01d addresses the device-profile Q4 pressure/navigation race in bridge
admission and selection ownership. See
`docs/designs/sonos-full-queue.md` for measured numbers and final gate evidence.

Incoming finite starts carry an occurrence-token/producer-lower-bound admission
ticket before entering the asynchronous core path. The serialized app-selection outbox
waits for that same occurrence's codec declaration before its one index command;
`latestOccurrence()` alone can still describe the preceding producer at this
point. Keep topology/edit fences, immutable promises and byte checks intact.

A controller move may retire an older app selection only when its retained WAV
already supplies its complete promise (or a finished upper-bound resource).
Keep incomplete declarations protected. Generation-rebuild edit counts are
logged after both removal and row publication complete.


## Decisions — FULLQ-01d cache-pressure admission

REPEAT-01. Acquire with the LMS repeat mode, keeping speaker shuffle off.
Change the setting through the existing unanswered-write path only when
the target changes. Restore the saved mode on release. Restrict repeat to
complete local queues with one full row per track (see README). LMS shuffle
must keep its order across cycles. The speaker app's mode changes are outside
this contract.

A prepared same-row producer shares the current audio. Keep its clock parked
until the speaker goes from the end back to the beginning while playing.
Adopt that producer once and report STMs through the ordinary observation
path. A prepared last-to-first wrap also takes the natural path. If LMS still
has the old policy's successor after a live switch, report the observed
selection through the existing index or rewind arbiter. A stop with a
cancelled repeat pending also needs LMS stop to retire that successor.

Room status exports position_ms with position_mono_ms for the audible
millisecond clock. Both are null when unavailable. Project from the monotonic
timestamp only while playing. This is separate from the stream SHM contract.

Decode-ahead uses the playlist repeat policy: repeat-one stays at the current
index; repeat-all wraps to index zero. Using an out-of-range successor at the
last row misclassified the start as a stream handoff and blocked the selection
outbox. An owned-selection log described a queued ticket, not available audio.

Before admitting a natural successor, reject a metadata snapshot whose current
index differs from the producer that requested it. LMS can change its index
before its q reaches the bridge; opening the obsolete request against the
shared stream endpoint can consume the new source's prefix. There is no
cancellation settling delay. Controller navigation to another index retires
an older app command's echo authority while preserving its live declaration;
a later controller return must still perform its one TRACK_NR Seek.

Eviction invalidates only the lazy binding observed by the room. HTTP may have
already noticed eviction and queued a replacement; room cleanup must preserve
that newer activation. Log one decision=re-produced reason=evicted when the
replacement binds, including natural decode-ahead. Keep static rows and URIs,
immutable declarations, producer admission tickets, arbiter and outbox fences.

Owner-updated full-gate rule: start when no other task runs python3 -m pytest
or make test. Ignore load average because network-disk waits contribute to it;
an idle session of another task does not block admission. Earlier load/CPU waits remain in
the report as historical evidence. Record any wait for another test process. Run make test detached
and retain its exit status and monotonic runtime independently of the session.
The consumer checkout is supplied explicitly and read-only.

An app command's admission also carries the exact q+s request serial. If that
response arrives after LMS already exposes another index or source URL, keep
its shared-endpoint HTTP request unopened. The newer controller's q+s has a
different serial and may admit the new source. An occurrence lower bound alone
cannot distinguish these responses when the first producer was never admitted.

Repeat-wrap row admission does not imply a gapless DSP continuation across the
album boundary. Preserve the original linear source-class continuation fence,
so the first row's frame-zero conversion prefix remains unchanged on Back.

Publish known relay-source classification at producer admission, including
producers paired to retained rows. A paired producer bypasses append's new-row
path. Leaving the classification unknown incorrectly applies the core's remote
successor delay to a local file. With `YENEY_CONVERTED_JOIN=exact` that delay can
also withhold the successor needed for the final FIR frames of a converted
track. With `separate`, the default, each converted track starts at phase zero
with empty filter history and pads its end without requesting successor
samples. Explicit finite-remote played-end rules remain unchanged.

Admission fences cannot make LMS's shared `/stream.mp3?player=...` endpoint
immutable: LMS can switch sources after a metadata read and before the old
HTTP GET runs. Frame-zero native local FLAC, ALAC and WAV producers therefore bind encoded
input to `/music/<admitted-id>/download`. The original stream still supplies
Slimproto flow and status; it cannot supply another row's bytes to the decoder.
The replacement input uses bounded socket/decoder buffers, closes on producer
cancellation and follows the core's existing byte credits. Its own validated
HTTP EOF completes the source if the shared request lost a prefix. It does not
cache entire encoded files or issue another LMS selection command. Nonzero in-item seeks, remote,
transcoded and stream-mode input retain their existing path. Container parsing,
conversion and the core pin are unchanged; ALAC/WAV startup remains core work.

An index change starts the new row at frame zero; the previous run's LMS
elapsed status cannot become its seek offset. Explicit same-row seek and rewind
authority remains. The bridge sink also clears a stale admission origin when
the decoder reports source frame zero, including an unpaired reproduction.
Otherwise a correct full WAV can be mistaken for a seek suffix and replaced
when it becomes history. Nonzero and unknown decoded seek coordinates keep
their existing handling.

An active HTTP response holds its admitted audio under the store's eviction
lock until that response closes. Ordinary metadata handles and HEAD probes do
not hold audio. Under quota pressure the store continues evicting other
eligible history; closing the response immediately restores eligibility.
Explicit release/cancellation still invalidates the response. This closes the
app-selection interval before its event/poll reaches the room: previously a
retained row could be evicted halfway through its promised WAV response.
Lazy resolution acquires this response lease atomically with eviction before
returning a producer. No navigation-wide protection, quota increase, deadline
change or test retry is used. A focused HTTP test triggers quota pressure during
body transmission, verifies the complete bytes and bounded quota, then verifies
post-close eviction and explicit revocation.

Selection-clock authority follows the audible row and its source URL, including
when decode-ahead has already admitted another producer. A same-row LMS seek
retains its requested offset; a different row starts from zero. An exact q+s
response to the bridge's own playlist-index command starts at zero, while an
explicit speaker-rewind ticket keeps its own offset. Native download transport
uses the core connection's resolved peer address, preserving hostname-based
LMS configuration without another DNS operation in the event loop.

Preserve the negotiated native representation. LMS advertises WAV as raw PCM
(`p`), so source-bound WAV input removes RIFF chunk headers, padding and
non-audio chunks before feeding the unchanged decoder. The original FULLQ-01d pin withheld early length information and sealed raw
PCM only at EOF. TIMING-03b P3 replaces that restriction for validated full
container responses, while inconsistent headers retain EOF publication.
The transport regression covers fragmented WAV chunks, odd padding and trailing
metadata, and verifies that only the original PCM payload reaches the decoder.

Automatic history eviction is recoverable cancellation, including the interval
after an HTTP response completes and before its app selection is observed.
Speaker observation invalidates an evicted lazy binding at that point, retains
the row/URI, and lets its existing selection ticket re-produce the source. It
must not classify a missing cache entry as a room fault and remove the queue.
The normal quota keeps running after response close; the existing one-command
selection and reasoned replacement publication remain authoritative.

## FULLQ-01d scaling measurements

Retained measurements on binary SHA256 `ee210e03b221d679270e76a4d62efef4f6622c7cbc9c2c8a8e663888d9e19d79`, reused under the owner instruction; no final-binary R2 rerun.

Device profile: 30 ms SOAP, 400 ms transition, 50 ms GENA. Generated distinct
PCM, with source files near 4, 16 and 40 decimal MB. Jump is an LMS selection of
an unproduced row; Next uses a fully produced decode-ahead row. Times end at
the first audible PCM byte after the WAV header. R1/D1–D3 retain 24 MiB; these
size measurements use 512 MiB for the large files and prepared references.
Default fixtures and core pin `9d5aa42` are unchanged.

| Source | Nominal MB | File MB | Unproduced jump s | Produced Next s | Source MB at first decoder PCM | Whole-input MB/s |
|---|---:|---:|---:|---:|---:|---:|
| ALAC tail moov | 4 | 4.060 | 1.698 | 0.411 | 4.060 | 3.632 |
| ALAC tail moov | 16 | 16.061 | 4.827 | 0.404 | 16.061 | 3.712 |
| ALAC tail moov | 40 | 40.063 | 11.384 | 0.414 | 40.063 | 3.713 |
| ALAC faststart | 4 | 4.060 | 0.583 | 0.405 | 0.033 | — |
| ALAC faststart | 16 | 16.061 | 0.594 | 0.401 | 0.033 | — |
| ALAC faststart | 40 | 40.063 | 0.584 | 0.430 | 0.049 | — |
| FLAC | 4 | 4.068 | 0.593 | 0.414 | 0.049 | — |
| FLAC | 16 | 16.072 | 0.594 | 0.415 | 0.049 | — |
| FLAC | 40 | 40.079 | 0.595 | 0.428 | 0.049 | — |
| WAV | 4 | 4.057 | 2.817 | 0.409 | 0.016 | 1.922 |
| WAV | 16 | 16.053 | 9.067 | 0.401 | 0.033 | 1.921 |
| WAV | 40 | 40.043 | 21.578 | 0.401 | 0.016 | 1.921 |

Tail-moov ALAC jump cost grows by 0.2696 s per source MB (3.709 MB/s equivalent); fitted fixed overhead is 0.560 s.

WAV jump cost grows by 0.5214 s per source MB (1.918 MB/s equivalent); fitted fixed overhead is 0.700 s.

The byte counts are taken at first decoder PCM output, before the renderer transition. Input-EOF records identify the whole-source publication barrier; raw WAV can decode PCM earlier while its finite output declaration remains pending until EOF. Effective
whole-input rates reflect the player poll cadence and decoder backpressure in
the revisions measured for this table. The current core continues while input
or decoded audio can move and waits for readiness when blocked. The historical
rates measure end-to-end input progress. Prepared Next results isolate the cost
after production. ALAC metadata-at-EOF and WAV raw-PCM finite-length publication changes
belong to `yeney-core`. Their existing 12-row C2 audible-latency assertions
remain enabled and failing; no ALAC/WAV C2 timing check is added to `make test`.

A source-admission status can also precede LMS installing a same-row seek
clock: the seed-8675309 soak requested 16 seconds, while admission briefly
reported 17 before the stream opened; the decoded frame and subsequent status
confirmed 16. For an LMS seek still waiting to play, reconciliation uses the
post-decode status for that audible index rather than the admission clock.
Explicit speaker-rewind tickets retain their requested offset. No wait, retry
or assertion change is involved.

Stopped native producers retain reusable unfinished prefixes. Such prefixes
are parked for normal quota eviction once unprotected and without an HTTP
response; resuming append makes them active again. Previously these prefixes
were neither finished nor faulted, so repeated converted-source selections
could exhaust 24 MiB despite evictable history and trigger room-fault cleanup.
Parking preserves the immutable promise and prefix bytes without reserving
storage indefinitely. Active response leases and current/next protection win.

The pre-existing 250 ms unopened shared-source cancellation guard remains
for legacy inputs, including its regression assertion. Immutable native inputs
bypass it because their HTTP identity is independent of the player stream.
This preserves the old fallback contract without using a settling delay to
solve native Q4. The second full run passed all navigation and pressure soaks
but exposed this removed fallback contract; it exited 2 after 2474.540 seconds.

Queue backup defaults to off. A takeover uses the existing UpdateID-fenced
removal. With `YENEY_QUEUE_BACKUP=1`, it first saves a fresh room-named playlist,
verifies the returned ID and title, and rechecks the queue revision and rows.
At rest, a separate worker keeps the newest backup (including any ties in
the title's minute) and removes eligible older backups with the exact title
format for that room. Rename a backup or edit its tracks while leaving it
nonempty to preserve it. Earlier versions' backup titles are left alone.
Cleanup empties a nonempty backup with UpdateID 0 before destroying it.
If a cleanup request fails or goes unanswered, the next rest starts with
a fresh read. Transport commands continue on the room worker.

Repeat wrap also checks eviction at the append point of use. After an HTTP
response closes, quota eviction can precede periodic row cleanup; a new
frame-zero producer must clear the old evicted binding and publish through
the existing lazy row. It must never append a duplicate row for that token.
The seed-314159 full-gate soak exposed a thirteenth row at move 158; the
existing immutable-row assertion remains unchanged.

A source fault belongs to its producer occurrence. When LMS q has already
cancelled that occurrence, append ignores its stale non-storage source fault;
it cannot tear down a replacement that is already decoding. Storage faults
and source faults without a later cancellation retain their failure paths.
The pressure soak exposed a truncated shared-stream response immediately
before q, followed by a healthy immutable replacement and then stale cleanup.

## FULLQ-01d validation — not accepted

Implementation commit `5b9baef` was pushed while detached full-gate attempt 6
ran, as the owner requested. Attempt 6 exited 2 after 5382.480 monotonic seconds
(89.708 minutes). D3's 213 pressure moves, all three final-binary D1 runs, D2
for native ALAC and converted 96 kHz FLAC, all targeted navigation, and all
three original 200-move soaks passed. Their success does not constitute a
successful complete gate.

The unchanged core `decimator_quality.py` speed requirement failed: median
13.6708x real time versus the required 20x, from five runs
[14.6686, 13.4995, 13.6708, 16.725, 13.4775]. Signal-quality metrics passed;
the cause of lower throughput was not established. No core change, threshold
relaxation, rerun, or further production fix follows this failure, under the
owner's final instruction. The final gate did not reach the mandatory consumer;
the earlier read-only consumer remainder precheck passed `require_v1=True` at
commit `f640132`, which does not replace final full-gate acceptance.

The run exceeded 60 minutes, so `test-fast` was added for C++ unit checks and
device-profile Q4; `test` retains every existing check and all four soaks.
`test-fast` was not run after the failure because the owner instructed report
and stop. Its under-20-minute acceptance remains unverified. Core pin
`9d5aa42` is unchanged. R2 and ten retained D1 passes remain explicitly scoped
to binary `ee210e03`, as the owner directed. No deployment occurred.

The not-accepted report includes every fault found, its cause and fix, the
attempt-6 failure, and a structural ownership/state-machine assessment:
`/home/codex/src/reports/yeney-fullq-01d-report.md`.

## Speaker position source

Queue mode selects the read-only local WebSocket automatically, with UPnP as
fallback; --position-source overrides YENEY_POSITION_SOURCE, room and global
configuration, then default auto. Force upnp for the prior observation path.
Room status exposes position_source and position_precision on each switch.
There is one persistent local connection per room, polling at 20 Hz while
playing/transitioning and 1 Hz otherwise, with state/item event subscriptions.
Use midpoint sample times, discard RTT above 200 ms, and take the median offset
at rate 1.000 over the last 2.5 seconds. State/item changes reset immediately;
a discontinuity above 150 ms triggers an immediate confirmation poll and reset.
The first sample is usable. Socket/command failure falls back; retry after
30 seconds. A sample older than three seconds is unusable.

Speaker seek/rewind detection uses milliseconds; exact UPnP owned URI identity,
the selection arbiter, I1–I6 and immutable audio promises remain authoritative.
The STAT getter evaluates the fit at request time.
CoreQueueSink measures elapsed time for LMS from the recorded seek position
even while renewing the exact clock. It reports zero until that position is
reached. Ordinary UPnP starts still use the first observation as origin.
The host requests an immediate STMt through Player::requestStatus after
confirmed discontinuities, audible item and playback-state changes, source
switches and a known speaker-rewind echo.
Sonos starts an in-row LMS seek at a whole second. For a fractional target
the bridge requests one more STMt when the precise playing position first
passes the target, so LMS stops extrapolating from a 1 ms timer or holding
a zero header. Verification uses the whole second sent to Sonos and counts
advancement from the landing event when observed. The 500 ms tolerance,
buffering reports and whole-second seeks are unchanged.
The core handles requests on its next control-loop turn, coalescing extra
status reports to at most one per 50 ms without moving the periodic heartbeat.
The old maximum 500 ms reconciliation tolerance is retained; precise-source
errors require measurement rather than assuming whole-second accuracy.
See docs/designs/speaker-position-source.md and the final report for measured
figures and acceptance limitations. The owner probe is read-only; this task
never deploys or contacts speakers.

## Decisions — TIMING-03

Use a 2.5-second median offset at rate 1.000: the measured ten ppm rate error
contributes only 0.025 ms over this window, while a median limits isolated
latency asymmetry. Request confirmation immediately after a suspected seek;
a regular second 5 Hz poll could itself consume the detection budget. Wake
the room worker every 20 ms while its precise source is active, retaining
100 ms for the UPnP path and the existing SOAP poll interval.

The core's original queueRelativeClock option subtracts the first observation,
which loses even a precise source's initial phase. Implement source-specific
origin handling in QueuePathSink and retain the unchanged core/pin. The
UPnP path keeps its prior origin semantics. A retained item's old owner is not
necessarily the new producer's audible occurrence after rewind; use the
latter for the fitted clock callback. Integer time commands keep integer
rewind tickets, so the clock subtracts the offset actually installed by LMS.

Treat failed development measurements as failures, not baselines to rewrite.
Record all final-binary transition checks; periodic STAT cadence may still
limit how quickly an arbitrary-phase seek becomes visible at LMS. Do not
change the core or issue extra LMS position mutations to conceal such a miss.
Owner speakers and deployment remain outside this task.

TIMING-03 validation remains not accepted: final test-fast exited 0 in
249.341 s (unchanged-base result: 0 in 173.413 s). The 120-second steady clock
meets its targets, but measured LMS alignment after app seek and rewind was
411.048 and 374.903 ms, exceeding 300 ms. The short post-seek creep estimate
also exceeded 0.1 ms/s. Full-gate admission requires a separate 30-second CPU
idle measurement of at least 85 percent and no other test process; do not
substitute a successful fast gate or a historical consumer check for it.

Full-gate admission was blocked by three 30-second /proc/stat idle samples:
13.643267%, 41.302780% and 7.146765%, all below 85%, with no other matching
test process. No full make test attempt started, so no full-gate exit 0,
soak acceptance or decimator acceptance is claimed. Independent T1–T8 red/green
pairs, different physical coordinator endpoint following, precise queue SHM
publication and the natural-boundary acceptance stimulus remain incomplete.


## TIMING-03b acceptance and gate admission

Compare midpoint LMS time queries at 4 Hz against true renderer position.
Use 120 seconds for steady playback and 60 seconds after each app seek,
rewind, LMS in-item seek, natural boundary and row switch. Each window requires
median error within 10 ms, at least 95 percent within 30 ms, no consecutive
error jump above 100 ms, and absolute fitted creep below 0.1 ms/s. Never
compute creep from a window shorter than 60 seconds. Event alignment must
reach 30 ms error within 300 ms.

The replacement gate admission rule uses no other task's pytest/make-test
process, cgroup cpu.stat usage below 15 percent of eight cores over 30 seconds,
and a standalone decimator speed measurement reaching the unchanged 20x
requirement. Record /proc/stat idle and load as information only. Repeat a
failed fitness measurement after five minutes; record the figures after an
hour without treating that alone as an end to the round. Run the final full
gate detached, preserving its exit status and monotonic runtime.

QueuePathSink sends queue audio to CoreQueueSink, which retains immutable WAV
items and supplies audible elapsed to the core. It does not publish a queue
SHM timing record. The stream-only TimingTap exports accepted decoder frames
without a local audible schedule. Neither that production coordinate nor YNPT's
decoded content_frame is an existing queue audible-position field. R5 therefore
leaves SHM v1 and YNPT unchanged; the unchanged require_v1 consumer remains
mandatory.


TIMING-03b position observations retain the accepted source midpoint separately
from projected sample time. After an acknowledged renderer seek, require a fit
with a newer accepted observation before announcing the new producer. Never
use a pre-seek fit with the post-seek owned URI. Invalidate the cached UPnP
identity after renderer seek completion so that it cannot authorize navigation
back to the previous row. No requested-position substitution or settling delay.


A renderer-confirmed PLAYING observation before a finite immutable item's end
also outranks temporary replacement-producer exhaustion. Do not send STMo and
pause a playing speaker merely because the local producer briefly trails its
precise clock. End-of-item and paused exhaustion checks remain active. The full
gate exposed this in F1's same-index concurrent readers; the sink regression and
F1 on both position sources retain all original assertions.


## Decisions — TIMING-03b P1 PCM origin

LMS 9.1.1 sends native WAV and AIFF as raw wire-p PCM, including seeks; strm
format fields do not change with the offset and the stream response has no
source-frame proof. Generated 16/44.1 and 24/96 stereo ramps confirmed all
requested captures at 0.229443, 5, 30 and 39.25 seconds. Never publish an
implicit zero-known PCM origin. The core accepts only a nonblocking host
pcmSourceStart callback carrying proven provenance. The bridge proves frame
zero from its full HTTP-200 immutable download after validating complete
RIFF/FORM response framing and locating the first audio payload. Partial and
shared-stream responses remain unknown. Native AIFF uses that same immutable
path with its original byte order and SSND offset. Unknown landing keeps the
existing separate-item fallback and cannot authorize in-item attachment.

Keep the production LampaStream consumer and its require_v1 gate unchanged.
Its generated full-frame-zero producer fixture now supplies its known origin
explicitly through the host API; the production standalone player does not.
All prior consumer assertions, PCM bytes and SHM fields remain unchanged.


## Decisions — TIMING-03b P2 tail-moov ALAC

The 3.7 MB/s startup barrier came from mirroring the shared stream's control-
loop input credits into the immutable download while the demuxer buffered mdat
until moov. Native full-file ALAC now inspects bounded leading box headers and
fetches the tail metadata with an explicit byte range starting at mdat's end.
LMS 9.1.1 honors explicit ranges but ignores suffix ranges. Validate HTTP 206,
Content-Length and the exact Content-Range against the original response.
Supply only the moov payload to the core; retain original sequential offsets.
The in-band moov must still match, so mismatched or missing metadata faults.
No whole-file encoded disk cache is used. Without range support, the immutable
source ingests against its own decoder backpressure rather than shared-stream
credits; ordinary FLAC, faststart and PCM paths retain their prior pacing.

The 4/16/40 MB tail-moov jumps fell from 1.700/4.830/11.403 seconds to
0.592/0.592/0.593 seconds. Twelve-row C2 passed: album 1.391 seconds, LMS
changes below 0.595 seconds, app changes about 0.400 seconds. The focused
pipeline delivers PCM before the unserved encoded tail; prefetched ordinary,
wide/co64 and trimmed containers retain exact samples and source coordinates.


## Decisions — TIMING-03b P3 raw PCM length

The immutable PCM transport reads format block width and data length before
feeding audio. A matching full HTTP response, RIFF/FORM length, audio-data
bounds and frame width allow pcmSourceFrames to publish the exact count at
header time. AIFF also requires COMM count to agree with SSND payload after
its offset. Trailing non-audio chunks and padding remain excluded. Inconsistent
headers provide no early count and retain EOF publication; a data chunk that
extends past the validated response consumes only the available audio bytes.
No requested time, LMS duration, padding synthesis or length estimate is used.
This length proof is independent of the source-origin known bit.


P3's 4/16/40 MB WAV jumps measured 0.592/0.593/0.593 seconds, versus the
prior 2.8/9.0/21.4-second growth. All sixteen after-matrix cases passed,
including four 12-row C2 runs, exact byte checks and both ALAC layouts.


## Decisions — TIMING-03b P4 MP3 content position

Keep minimp3's existing delay/padding removal unchanged. A valid Xing/Info
LAME-compatible extension plus a host-proven finite original resource at byte
zero permits content origin zero and an exact header-derived content count.
Recognize the LAME and Lavc labels used by the generated libmp3lame fixtures.
The native local MP3 path binds the admitted immutable download and provides
that proof only after its full HTTP-200 response header; seek, partial and
remote/endless paths provide no proof. A known count alone is not origin proof.

Six focused cases preserve identical pre-item PCM: full from-start, original
header under seek context, real MPEG seek suffix, endless prefix, absent LAME
information and absent Xing. Real LMS 9.1.1 removes 44 container/tag bytes from
the generated shared stream, but its decoded PCM matches the original download
exactly. SHM mixed-validity and proven/unproven MP3 tests keep the v1 prefix
byte-identical. The unchanged consumer gate passes.

## TIMING-03b full-gate attempt limit

The third allowed full-gate attempt passed targeted navigation and all registered
soaks, then exposed a missing -lssl in worker_fault_binary_test.py's private
fault-injection link. The corrected fixture passes D6 without changing any
assertion. The three-attempt limit prohibits a fourth full make test in this
round. Preserve the original nonzero full-gate result and run the remaining
commands separately; that continuation does not constitute full-gate acceptance.

## Decisions — TIMING-03c

The local API HTTP reader accepts chunked (including extensions and trailers),
Content-Length and close-delimited bodies with a 64 KiB decoded body limit and
16 KiB header/trailer limits. Header names and token values are case-insensitive;
the WebSocket accept digest remains exact. Socket timeouts and production
polling, fit, retry and navigation rules are unchanged. The fake defaults to the
16 November Port response framing (firmware 98.0-82170).

`yeney --position-source-check --ip <speaker> --seconds 30` uses the production
TLS, HTTP, WebSocket, subscription, command and status parser. It sends only
subscriptions and getPlaybackStatus, without constructing a room or contacting
LMS. Its 5/20 Hz comparison is diagnostic only. Output reports RTT quantiles,
slow-answer share and a least-squares playing-position residual; seeks and track
changes invalidate the interpretation of a single straight line.

Room status includes position_source_reason. New failed connection attempts
remind the journal at most once per 600 seconds, including after a long fallback.
The owner-only `tools/sonos-local-api-capture.py --ip <speaker> --seconds 60`
records redacted protocol evidence in /tmp on the owner's machine. Identifiers
are replaced after reassembling HTTP chunks; chunk lengths and Content-Length
are updated so the redacted capture remains parseable. Extensions and trailers
are retained, with a decoded JSON companion for future fixtures.

## Test scheduling

The full gate uses `tests/test-steps.json` as its only runtime step list.
`make test-serial` runs that list in the original order;
`YENEY_TEST_JOBS=1 make test` uses the same serial path. `make test` otherwise
uses one isolated group per available core; `YENEY_TEST_JOBS` overrides their number. The fast
gate remains serial: on 12 cores it took 220.5 seconds versus 249.5 seconds
with isolated parallel scheduling (the previous recipe took 213.8 seconds).

Shared binaries and core fixtures are built once before groups start. Pure
configuration tests that compile private fixtures run in a serial preparation
phase. Each parallel group has private loopback networking, IPC, shared memory,
`HOME`, `TMPDIR`, XDG directories and writable caches. The numeric user ID stays
the same. Bubblewrap is required. Groups have no route beyond loopback and read
the installed LMS and Perl dependencies from the shared cache without writing
there. Fixed `/tmp` and `/var/tmp` paths map to group-owned cache directories.

Checks that judge elapsed time, alignment, pacing, latency, speed or live soak
models run after the ordinary groups have finished. The parallel gate balances
these checks across isolated lanes, placing the longest checks first. Each
lane and the runner have disjoint physical cores. The default is five lanes
when there are enough physical cores. The targeted navigation
matrix is partitioned by position source and media group in the lanes.
Each failed lane check runs again alone after admission. A passing second
opinion records a load-sensitive verdict and preserves both logs. Pin future
runs of that check to the standalone phase in the manifest with the evidence.
The runner waits for the
container's cgroup processor use over 30 seconds to be below 15 percent of its
available cores and verifies conversion fitness of at least 20 times real time
before a full run and again before its quiet phase. Capacity is read afresh
from process affinity, effective cgroup cpusets and cgroup quotas. Host core
counts, load averages and host idle counters are not admission criteria.
Never start a gate while another round, pytest or a `make test` works in the
checkout, or while the consumer project's gate runs on the container.

`python3 tests/test-runner.py --list` prints stable step names and commands.
Run one check serially on the existing binary with
`python3 tests/test-runner.py --step NAME --no-build`. Failure output gives
a replay command that restores the manifest, test environment and isolation,
with a binary checksum, the group and the log path. Other groups
finish unless `YENEY_TEST_FAIL_FAST=1`. An interrupt terminates groups and their
descendants. A detached run can watch a designated stop file and use the
same cleanup when the file appears. Missing, duplicate, skipped or failed entries fail completeness;
the full gate also requires positive production `require_v1=True` evidence.

The terminal prints compact results in manifest order. The complete ordered
transcript remains in `combined.log`, with per-step logs and metrics in one
directory per group under the run directory printed at startup. Set
`YENEY_TEST_VERBOSE=1` for verbose output. The normal five-run retention policy
remains in effect. Scratch audio is removed; diagnostic text is retained.

To add a check, append a new stable name to the appropriate mode orders and add
its command, environment, mode membership, build-set references, phase and
reason to the manifest. Add a compilation rule to the Makefile if needed and
list its target in the referenced manifest build set. Do not add a second test
recipe. Commands retain Makefile-style dollar escaping. Mark `time_judging`
true and `phase` as `quiet` for a live-clock verdict; explain the reason. If
uncertain, use `quiet`. Simulated timestamp replays can use `parallel`; a
non-timing check that compiles a private fixture uses `serial`. Keep existing
names when inserting new checks.

Keep comparisons that prove a single round left program behavior unchanged in
that round's report. A permanent check must be able to pass after an ordinary
program change.
