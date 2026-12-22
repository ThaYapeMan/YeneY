# Unanswered transport commands

Read in the code. Queue transport writes go from `src/upnp/queue_actions.cpp` through the action callback in `src/queue_room.cpp` (`QueueRoom::Impl` constructor) to `QueueCoordinator::request` in `src/upnp/queue_coordinator.cpp`. An answered SOAP fault follows the existing error path except for the optional play mode. For an active room that owns its source, `QueueRoom::Impl::run` in `src/queue_relay.cpp` calls `roomFault`, releases the queue and tells LMS to stop. Release has its own error handling.

For Play, Pause, Seek and SetAVTransportURI, a missing HTTP status leaves the outcome open. In `src/queue_relay.cpp`, `confirmTransport` reads position, media and transport state through the patient read path. A lost read repeats only the observation. The bridge accepts a confirmed result even on the third attempt. Only evidence of the original state allows another send. Three unanswered attempts with that state end the room with the action name. An intervening change abandons the command and lets ordinary observation decide. The 20-second silence limit still applies.

| Command | Queue sender and caller | Effect without an answer |
|---|---|---|
| Play | `QueueActions::play`, `src/queue_relay.cpp` command and append, `src/queue_window_relay.cpp` reconcileWindow | Accept PLAYING on the same row and source |
| Pause | `QueueActions::pause`, `src/queue_relay.cpp` command | Accept PAUSED_PLAYBACK on the same row and source |
| Stop | `QueueActions::stop`, `src/queue_relay.cpp` ownershipIO | `src/upnp/queue_ownership.cpp` QueueOwnership::release logs cleanup failure and abandons the remaining cleanup writes. Local ownership has already ended. |
| Seek | `QueueActions::seekTrack` and `seekTime`, `src/queue_relay.cpp` append, `src/queue_window_relay.cpp` reconcileWindow | Accept the requested one-based Track on the same source, or RelTime on the same row from the requested second through elapsed playing time plus one second for rounding |
| SetAVTransportURI | `QueueActions::selectQueue`, `src/queue_relay.cpp` ownershipIO and append | Accept CurrentURI equal to the room’s own queue URI |
| SetPlayMode | `QueueActions::playMode`, `src/queue_relay.cpp` ownershipIO via QueueOwnership::acquire and release | Read GetTransportSettings. Accept the target and retry only if PlayMode still has the old value. An answered mode fault is logged and playback continues. |
| SetCrossfadeMode | `QueueActions::crossfade(bool)`, `src/queue_relay.cpp` ownershipIO via `src/upnp/queue_ownership.cpp` QueueOwnership::acquire and release | A missing status bypasses the pre-switch 7xx refusal retry. Acquisition faults the room. During restore, release logs the cleanup failure and stops cleanup. |
| SaveQueue | `QueueActions::save`, `src/queue_relay.cpp` ownershipIO via QueueOwnership::acquire for a foreign queue with backup enabled | Acquisition fails before verification or queue replacement. The room faults. A backup may already exist on the speaker. |
| Next | No SOAP sender. `src/queue_window_relay.cpp` reconcileWindow selects an LMS target using Seek when needed. | No Next reply to lose. Seek follows its own row. |
| Previous | No SOAP sender. The same selection path can seek to an earlier track or time. | No Previous reply to lose. Seek follows its own row. |

In stream mode, `src/upnp/own_speaker_control.cpp` OwnSpeakerControl::call logs the error and returns a failed result. Its play, pause and stop methods return false. In `src/yeney.cpp`, dispatchTransportIntent logs a failed direct command and dispatchDeferredStop logs a failed Pause or Stop. In `src/queue_path.cpp`, selectPath ignores the Stop result during handoff.

OwnSpeakerControl::playStream returns false if SetAVTransportURI fails, skipping Play, or if Play fails. In `src/yeney.cpp`, PlaySqueezeBoxLocked reports the failure. dispatchStreamStart and the stream restart path in dispatchTransportIntent can try the stream again after one second, up to three attempts, checking for existing playback first.
