# Unanswered transport commands

Read in the code. Queue transport writes go from `upnp/queue_actions.cpp` through the action callback in `queue_room.cpp` (`QueueRoom::Impl` constructor) to `QueueCoordinator::request` in `upnp/queue_coordinator.cpp`. No HTTP status raises `SoapFailure`. For an active room that still owns its source, `QueueRoom::Impl::run` in `queue_relay.cpp` calls `roomFault`, which releases the queue and tells LMS to stop. Release has its own error handling.

| Command | Queue sender and caller | Effect without an answer |
|---|---|---|
| Play | `QueueActions::play`, `queue_relay.cpp` command and append, `queue_window_relay.cpp` reconcileWindow | Room fault on resume, start or navigation |
| Pause | `QueueActions::pause`, `queue_relay.cpp` command | Room fault |
| Stop | `QueueActions::stop`, `queue_relay.cpp` ownershipIO | `upnp/queue_ownership.cpp` QueueOwnership::release logs cleanup failure and abandons the remaining cleanup writes. Local ownership has already ended. |
| Seek | `QueueActions::seekTrack` and `seekTime`, `queue_relay.cpp` append, `queue_window_relay.cpp` reconcileWindow | Room fault for a track or time seek |
| SetAVTransportURI | `QueueActions::selectQueue`, `queue_relay.cpp` ownershipIO and append | Room fault during queue selection |
| Next | No SOAP sender. `queue_window_relay.cpp` reconcileWindow selects an LMS target using Seek when needed. | No Next reply to lose. Seek follows its own row. |
| Previous | No SOAP sender. The same selection path can seek to an earlier track or time. | No Previous reply to lose. Seek follows its own row. |

In stream mode, `upnp/own_speaker_control.cpp` OwnSpeakerControl::call logs the error and returns a failed result. Its play, pause and stop methods return false. In `yeney.cpp`, dispatchTransportIntent logs a failed direct command and dispatchDeferredStop logs a failed Pause or Stop. In `queue_path.cpp`, selectPath ignores the Stop result during handoff.

OwnSpeakerControl::playStream returns false if SetAVTransportURI fails, skipping Play, or if Play fails. In `yeney.cpp`, PlaySqueezeBoxLocked reports the failure. dispatchStreamStart and the stream restart path in dispatchTransportIntent can try the stream again after one second, up to three attempts, checking for existing playback first.
