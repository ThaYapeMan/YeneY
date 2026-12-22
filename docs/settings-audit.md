# YeneY settings audit (24 October 2026)

Active room settings and compatibility readers; test-runner file/path variables are not room settings.
No active configuration variable has an unreachable implementation. `YENEY_PLAYER`
is only a compatibility warning, not an engine selector, and its existing warning is retained.

| Name | Reader | Still used | Decision |
|---|---|---|---|
| `YENEY_AUDIBLE_OFFSET_MS` | `src/timing_settings.h` | yes | Kept unchanged |
| `YENEY_AUDIO` | `src/audio_mode.h` | yes | Kept unchanged |
| `YENEY_DEBUG` | `src/debug_settings.h` | yes | Kept: new canonical debug list |
| `YENEY_DEBUG_EVENTS` | `src/debug_settings.h`, `src/upnp/own_speaker_control.cpp` | yes | Merged into YENEY_DEBUG; old alias retained with startup deprecation |
| `YENEY_DEBUG_STREAM` | `src/debug_settings.h`, `src/stream_debug.h` | yes | Merged into YENEY_DEBUG; old alias retained with startup deprecation |
| `YENEY_LMS_ICON` | `src/lms_icon.h` | yes | Kept unchanged |
| `YENEY_LMS_POSITION_FROM_MODEL` | `src/timing_settings.h` | yes | Kept unchanged |
| `YENEY_PAUSE` | `src/pause_mode.h` | yes | Kept unchanged |
| `YENEY_PLAYBACK_MODE` | `src/yeney.cpp` | yes | Kept unchanged |
| `YENEY_PLAYER` | `src/obsolete_player.h` | yes (warning only) | Kept compatibility warning only; no player-selection path |
| `YENEY_POLL` | `src/debug_settings.h`, `src/upnp/own_speaker_control.cpp` | yes | Merged into YENEY_DEBUG; old alias retained with startup deprecation |
| `YENEY_QUEUE_DISK_MIB` | `src/queue_item_store.cpp`, `src/queue_item_store.h` | yes | Kept unchanged |
| `YENEY_QUEUE_NEXT_DELAY_S` | `src/queue_protocol.h` | yes | Kept unchanged |
| `YENEY_QUEUE_POLL_MS` | `src/queue_room.cpp` | yes | Kept unchanged |
| `YENEY_START_LEAD_MS` | `src/start_lead.h` | yes | Kept unchanged |
| `YENEY_STOPPED_MEDIAINFO` | `src/debug_settings.h`, `src/upnp/own_speaker_control.cpp` | yes | Merged into YENEY_DEBUG; old alias retained with startup deprecation |
| `YENEY_STREAM_CONTENT` | `src/upnp/stream_content.h` | yes | Kept unchanged |
| `YENEY_STREAM_PACING` | `src/stream_pacing.h` | yes | Kept unchanged |
| `YENEY_TIMING_LOCKED_EVERY_S` | `src/timing_settings.h` | yes | Kept unchanged |
| `YENEY_TIMING_PRIOR` | `src/timing_settings.h` | yes | Kept unchanged |
| `YENEY_TIMING_PROBE` | `src/timing_probe_runtime.h` | yes | Kept unchanged |
| `YENEY_TIMING_PUBLISH` | `src/timing_settings.h` | yes | Kept unchanged |
| `YENEY_TIMING_RAW` | `src/timing_probe_runtime.h` | yes | Kept unchanged |
| `YENEY_TIMING_STALE_S` | `src/timing_probe_runtime.h` | yes | Kept unchanged |
| `YENEY_TITLE_FORMAT` | `src/upnp/title_format.h` | yes | Kept unchanged |
| `YENEY_UPNP` | `src/upnp/backend.h` | yes | Kept unchanged |

Only pure diagnostics/polling experiments were consolidated. Protected playback,
queue, metadata, pacing, backend and LampaStream timing settings are unchanged.
There are no runtime test-only environment hooks to merge; `YENEY_ACCEPTANCE_BINARY`
and `YENEY_REAL_LMS_*` configure the external acceptance harness rather than rooms
and remain unchanged so its test commands and scenarios remain the baseline ones.
