# Unanswered queue reads and commands

Read in the code. Queue transport writes go from `src/upnp/queue_actions.cpp` through the action callback in `src/queue_room.cpp` (`QueueRoom::Impl` constructor) to `QueueCoordinator::request` in `src/upnp/queue_coordinator.cpp`. An answered SOAP fault follows the existing error path except for the optional play mode. For an active room that owns its source, `QueueRoom::Impl::run` in `src/queue_relay.cpp` calls `roomFault`, releases the queue and tells LMS to stop. Release has its own error handling.

For Play, Pause, Seek and SetAVTransportURI, a missing HTTP status leaves the outcome open. In `src/queue_relay.cpp`, `confirmTransport` reads position, media and transport state through the patient read path. A lost read repeats only the observation. The bridge accepts a confirmed result even on the third attempt. Only evidence of the original state allows another send. Three unanswered attempts with that state end the room with the action name. An intervening change abandons the command and lets ordinary observation decide. The 20-second silence limit still applies.

| Command | Queue sender and caller | Effect without an answer |
|---|---|---|
| Play | `QueueActions::play`, `src/queue_relay.cpp` command and append, `src/queue_window_relay.cpp` reconcileWindow | Accept PLAYING on the same row and source |
| Pause | `QueueActions::pause`, `src/queue_relay.cpp` command | Accept PAUSED_PLAYBACK on the same row and source |
| Stop | `QueueActions::stop`, `src/queue_relay.cpp` ownershipIO | `src/upnp/queue_ownership.cpp` QueueOwnership::release ends local ownership first. confirmStop reads position, source and state before any repeat. Only an active retired row authorizes another Stop. |
| Seek | `QueueActions::seekTrack` and `seekTime`, `src/queue_relay.cpp` append, `src/queue_window_relay.cpp` reconcileWindow | Accept the requested one-based Track on the same source, or RelTime on the same row from the requested second through elapsed playing time plus one second for rounding |
| SetAVTransportURI | `QueueActions::selectQueue`, `src/queue_relay.cpp` ownershipIO and append | Accept CurrentURI equal to the room’s own queue URI |
| SetPlayMode | `QueueActions::playMode`, `src/queue_relay.cpp` ownershipIO via QueueOwnership::acquire and release | Read GetTransportSettings. Accept the target and retry only if PlayMode still has the old value. An answered mode fault is logged and playback continues. |
| SetCrossfadeMode | `QueueActions::crossfade(bool)`, `src/queue_relay.cpp` ownershipIO via `src/upnp/queue_ownership.cpp` QueueOwnership::acquire and release | A missing status bypasses the pre-switch 7xx refusal retry. Acquisition faults the room. During restore, restoreCrossfade reads the setting before any repeat and still allows play mode restoration. |
| SaveQueue | `QueueActions::save`, `src/queue_relay.cpp` ownershipIO via QueueOwnership::acquire for a foreign queue with backup enabled | Acquisition fails before verification or queue replacement. The room faults. A backup may already exist on the speaker. |
| Next | No SOAP sender. `src/queue_window_relay.cpp` reconcileWindow selects an LMS target using Seek when needed. | No Next reply to lose. Seek follows its own row. |
| Previous | No SOAP sender. The same selection path can seek to an earlier track or time. | No Previous reply to lose. Seek follows its own row. |

In stream mode, `src/upnp/own_speaker_control.cpp` OwnSpeakerControl::call logs the error and returns a failed result. Its play, pause and stop methods return false. In `src/yeney.cpp`, dispatchTransportIntent logs a failed direct command and dispatchDeferredStop logs a failed Pause or Stop. In `src/queue_path.cpp`, selectPath ignores the Stop result during handoff.

OwnSpeakerControl::playStream returns false if SetAVTransportURI fails, skipping Play, or if Play fails. In `src/yeney.cpp`, PlaySqueezeBoxLocked reports the failure. dispatchStreamStart and the stream restart path in dispatchTransportIntent can try the stream again after one second, up to three attempts, checking for existing playback first.

## Observations and queue edits

Read in the code. The room constructor in `src/queue_room.cpp` installs readRecovery before the worker starts. Every room SOAP Get and Browse enters QueueCoordinator::raw and read in `src/upnp/queue_coordinator.cpp`. Nested reads retry the enclosing observation. Patient means waitForSpeakerRead in `src/queue_relay.cpp` backs off until an answer or 20 seconds of speaker silence. The latter ends active playback with speaker-unreachable. Release uses the same patient reads, including during shutdown. The idle playlist cleanup worker has a separate coordinator.

| Action | Caller under src | Patient and effect of losing the answer |
|---|---|---|
| Device description GET | upnp/queue_coordinator.cpp discover | Patient during room discovery |
| GetZoneGroupState | Same file, currentRoom via fence and queue_relay.cpp ownershipIO | Patient before deciding ownership |
| Browse Queue | upnp/queue_coordinator.cpp browseOnce via queue_relay.cpp ownershipIO, confirmEdit, advancePrefix, checkAppendQueue, confirmAppend and queue_window_relay.cpp removeWindowRows, configureWindowEdits, replaceAnchoredSegments, rebaseWindow | Patient, restart snapshot to avoid mixing revisions |
| Browse ContentDirectory | Same coordinator, playlistsOnce via ownershipIO for backup verification | Patient, restart listing |
| GetPositionInfo | queue_speaker.cpp readIdentity and observe, queue_relay.cpp readTransport, queue_window_relay.cpp findEditAnchor and removeWindowRows | Patient, obtain position before deciding |
| GetTransportInfo | queue_speaker.cpp readIdentity and queue_relay.cpp readTransport | Patient, retry state observation |
| GetMediaInfo | Same two callers, queue_room.cpp constructor action callback, queue_relay.cpp ownershipIO and coordinator releaseTransport | Patient, check source before proceeding |
| GetCrossfadeMode and GetTransportSettings | queue_relay.cpp ownershipIO via upnp/queue_ownership.cpp acquire and release | Patient, wait for saved or observed setting |
| AddURIToQueue, AddMultipleURIsToQueue and RemoveTrackRangeFromQueue | upnp/queue_actions.cpp via queue_relay.cpp enqueue, ownershipIO and queue_window_relay.cpp insertWindowRows and removeWindowRows | Writes use confirmEdit where wrapped. Patient Browse distinguishes applied from unchanged before retry. Three misses with unchanged state fault active playback. Release catches errors. |
| Browse, ReorderTracksInSavedQueue and DestroyObject | upnp/queue_coordinator.cpp prunePlaylists | Separate idle pass without patient recovery. Errors stay outside playback. |
| Local info, playback and playbackMetadata subscribe, playback getPlaybackStatus | speaker_websocket.cpp LocalSession::open, subscribe and WebsocketSpeakerPosition::Impl::run | Independent connection. A command unanswered for three seconds ends the connection. Fall back to UPnP while reconnecting. |

The historical Browse and GetPositionInfo timeouts do not identify a unique caller. No active caller bypasses recovery for a missing status. In `src/upnp/http.cpp`, httpRequest records status before reading the body and retains it on timeout. At d0041d2 QueueCoordinator::request counted this as an answer and raised SoapFailure. Both request and discover now retry a missing status or an incomplete HTTP 200 through the same patient path. Complete refusals still reach the existing fault handling.


## Release and return

In `src/queue_relay.cpp`, releaseSpeaker records the exact retiring addresses.
In `src/upnp/queue_ownership.cpp`, release attempts Stop, owned range removal,
crossfade and play mode in order. A failure is logged per step. A confirmed
foreign transport ends cleanup. Each write rechecks identity and source.
A lost removal uses confirmEdit and a fresh revision. A lost setting requires
readback of its previous value. The three-attempt rule applies to Stop too.

After 20 seconds of silence the worker leaves an open Stop. In
`src/queue_relay.cpp`, finishOpenStop requires fresh speaker activity and
checks the speaker and the public LMS playlist status. If LMS remains stopped
and the speaker still plays a retiring address, the worker finishes Stop and
cleanup. A new selection disarms the old request. In `src/queue_speaker.cpp`,
externalStop retains rows after a source takeover. Those rows have no open
Stop, so a press can still select them in LMS.
