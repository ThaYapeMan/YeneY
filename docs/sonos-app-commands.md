# What the Sonos app sends to a speaker

This document records the commands the Sonos app for Windows sends to a Sonos speaker over the
local network, as captured on the author's own system. YeneY's tests imitate the Sonos app; the
imitation must send what the real app sends, and this is the reference for it.

Everything here is **measured**: read from network captures of the real app, not taken from other
projects or from documentation. Where something is not known, it says so.

## How it was measured

- **App:** Sonos app for Windows, version 90.0 (version read on 26 December 2026).
- **Speakers:** two Play:1 and a Port, firmware as installed in December 2026.
- **Captures:** four recordings on 26 and 28 December 2026, made on the PC that runs the app,
  limited to traffic between that PC and the speakers. The speaker was playing a YeneY queue
  (queue rows served by the bridge) in all of them.
- **Not captured:** the Sonos app for iOS or Android; the encrypted channel (see "Grouping").

The captures themselves hold private network details and are not part of this repository.

## Transport

- The app controls the speaker with UPnP SOAP calls over plain HTTP on **port 1400**.
- The app learns the speaker's state from the speaker's **event messages** (UPnP `NOTIFY`), sent
  to a port the app opens on the PC. It subscribes to at least:
  - `/MediaRenderer/AVTransport/Event`
  - `/MediaRenderer/RenderingControl/Event`
  - `/MediaRenderer/Queue/Event`
  - zone group topology events (seen arriving; the subscription itself was made before the
    recordings started)
- The app does **not** poll the position steadily. It calls `GetPositionInfo` in short bursts
  after a command: 38 calls in five minutes in one capture, 135 calls in ten minutes across
  three others.
- Every call carries `InstanceID=0`. Calls to `RenderingControl` also carry `Channel=Master`.

Control paths:

| Service | Path |
|---|---|
| AVTransport | `/MediaRenderer/AVTransport/Control` |
| RenderingControl | `/MediaRenderer/RenderingControl/Control` |
| ContentDirectory | `/MediaServer/ContentDirectory/Control` |

## Commands, by what the user does

### Play and pause

| User action | Call | Arguments |
|---|---|---|
| Play | `AVTransport#Play` | `Speed=1` |
| Pause | `AVTransport#Pause` | none |

The app has no Stop button; it never sent `Stop`.

### Moving within a track (scrubbing)

| User action | Call | Arguments |
|---|---|---|
| Drag the position bar and release | `AVTransport#Seek` | `Unit=REL_TIME`, `Target=H:MM:SS` |
| Drag the bar while paused | the same single `Seek` | the speaker stays paused |

- **One** `Seek` per drag, sent on release. Nothing is sent while dragging.
- The target is in **whole seconds** (`0:03:33`). The app never sent a fraction.

### Next and Previous

| User action | Call | Arguments |
|---|---|---|
| Next | `AVTransport#Next` | none |
| Previous, 1.8 s into a track | `AVTransport#Previous` | none |
| Previous, 9 s or more into a track | `AVTransport#Seek` | `Unit=REL_TIME`, `Target=00:00:00` |

- So "Previous" means "restart this track" once the track has played for a while, and "go to the
  previous track" early in a track. The app decides; the speaker just gets one of the two calls.
- **Not known:** where between 1.8 s and 9 s the app changes from one to the other.
- Note the two spellings of zero: the Previous button sends `00:00:00`, a drag sends `H:MM:SS`
  with a single hour digit.

### Choosing a row in the queue

| User action | Call | Arguments |
|---|---|---|
| Double-click a queue row | `AVTransport#Seek`, then `AVTransport#Play` | `Unit=TRACK_NR`, `Target=<row number, from 1>`; then `Speed=1` |

- The `Play` follows the `Seek` by 40 to 77 ms. Both are always sent, also when the speaker is
  already playing.

### Repeat and shuffle

| User action | Call | Arguments |
|---|---|---|
| Repeat button, successive presses | `AVTransport#SetPlayMode` | `NewPlayMode=REPEAT_ALL`, then `REPEAT_ONE`, then `NORMAL` |
| Shuffle on | `AVTransport#SetPlayMode` | `NewPlayMode=SHUFFLE_NOREPEAT` |
| Shuffle off | `AVTransport#SetPlayMode` | `NewPlayMode=NORMAL` |

- After a shuffle change the speaker announces a new queue revision, and the app reads the queue
  again about 0.2 s later (see "Reading the queue").
- **Not captured:** shuffle and repeat switched on together (`SHUFFLE`, `SHUFFLE_REPEAT_ONE`).

### Crossfade

| User action | Call | Arguments |
|---|---|---|
| Crossfade on | `AVTransport#SetCrossfadeMode` | `CrossfadeMode=1` |
| Crossfade off | `AVTransport#SetCrossfadeMode` | `CrossfadeMode=0` |

### Editing the queue

| User action | Call | Arguments |
|---|---|---|
| Drag a row to another place | `AVTransport#ReorderTracksInQueue` | `StartingIndex=<row>`, `NumberOfTracks=1`, `InsertBefore=<row>`, `UpdateID=<the queue's current revision>` |
| Remove one row | `AVTransport#RemoveTrackRangeFromQueue` | `UpdateID=0`, `StartingIndex=<row>`, `NumberOfTracks=1` |
| Clear the queue | `AVTransport#RemoveAllTracksFromQueue` | none |

- Rows count from 1.
- The reorder call carries the queue's real revision number; the remove call sends `UpdateID=0`.
- Clearing the queue stops the speaker (`TransportState=STOPPED`, zero tracks).
- After each edit the app reads the queue again.

### Reading the queue

| When | Call | Arguments |
|---|---|---|
| At start, and after every queue or shuffle change | `ContentDirectory#Browse` | `ObjectID=Q:0`, `BrowseFlag=BrowseDirectChildren`, `Filter=dc:title,res,dc:creator,upnp:artist,upnp:album,upnp:albumArtURI`, `StartingIndex=0`, `RequestedCount=100`, `SortCriteria=` (empty) |

- The app asks for 100 rows at a time. Queues longer than 100 rows were not captured.

### Volume and mute

| User action | Call | Arguments |
|---|---|---|
| Move the room's volume slider | `RenderingControl#SetVolume` | `DesiredVolume=<0 to 100>` |
| Mute on / off | `RenderingControl#SetMute` | `DesiredMute=1` / `DesiredMute=0` |

- While the slider moves the app sends a **run** of `SetVolume` calls, 20 to 90 ms apart (twelve
  calls for one upward move).
- **The group's volume slider is not a group call.** With two rooms grouped, the app sent a
  separate `SetVolume` to each member at the same moment, each with that member's own new value.
  No `GroupRenderingControl` call was seen.

### Grouping

- **Grouping and ungrouping do not use port 1400.** At the moment of grouping, 20 to 40 kB passed
  between the app and one speaker on the **encrypted port 1443**; its content cannot be read.
  Which speaker receives it differed between recordings.
- After the change, the speakers announce the new groups in their zone group topology events.
- Once grouped, all transport commands (seek, Next, Play, Pause, play mode) go to the group's
  coordinator on port 1400, in exactly the forms above.

### Housekeeping calls

Seen regularly, with no user action behind them:

- `AVTransport#GetRemainingSleepTimerDuration`
- `AVTransport#GetPositionInfo` (in bursts after commands)
- `MusicServices#ListAvailableServices` (to a speaker after a group change)

## How long the speaker takes

Time from the command to the speaker's `TransportState=PLAYING` event, measured on a Play:1 that
reaches the network over Sonos's own radio link:

| Command | Alone | In a group of two |
|---|---|---|
| Seek (scrub) | 0.53 to 1.00 s | 0.85 to 1.42 s |
| Play after pause | 0.78 to 0.84 s | 0.99 s |
| Next | 0.81 s | 1.12 s |
| Previous | 0.77 s | not measured |
| Double-click on a row | 0.96 s | not measured |

- `TRANSITIONING` is announced 0.2 to 0.45 s after the command in both cases.
- The group's extra time varied between recordings: about half a second in two of them, close to
  nothing in the third.
- `SetPlayMode`, `SetMute`, `SetCrossfadeMode`, `Pause` and the queue edits are confirmed by an
  event within about 0.1 to 0.2 s.

## What is not known

- The Sonos app for iOS and Android: never captured.
- The content of the encrypted channel on port 1443 (grouping, and whatever else uses it).
- The exact moment at which Previous changes from "previous track" to "restart this track".
- Shuffle and repeat combined; queues longer than 100 rows; adding rows from the app; alarms and
  sleep timers.
- Whether other app versions send the same.
