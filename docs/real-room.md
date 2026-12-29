# Guarded room checks

Copy `tests/real_room.example.json` outside the repository and supply the
gateway endpoint and player IDs. Run from the repository root with Python 3.10+.

```sh
python3 tests/real_room.py --config ~/.config/real-room.json --room Loft
```

This **replaces the LMS playlist**. Use only a gateway that enforces the room
lease and automatic mute. A fixed-level output may still be audible. No volume
write is sent. The default admits only stopped players. Set `interrupt` only
with explicit permission to interrupt playback. Exit 75 means unavailable.
The minute limit includes setup after discovery, idle time and retries. Allow
for previous runs when setting it. Library hours use Europe/Amsterdam.

A failed case gets two more attempts. Each attempt remains in the table even
if the next passes. Exit 1 includes any failed or denied case. Use repeated
`--only '01 album'` arguments to select cases. SIGINT, SIGTERM and SIGHUP trigger
the same stop, clear, mode and mute restoration as normal completion.

Keep the timestamped directory and adjacent tarball in
`.test-cache/realroom-01/` private. They contain the command ledger, raw
answers including library metadata, selections, before and after state,
case intervals with bridge journals, and the table. Remove them after review.

## What the figures mean

* The script chooses a numbered FLAC album and samples each library type,
  separating FLAC rates. It compares all LMS IDs in order, then speaker row
  durations against LMS to within one second for whole-second UPnP values.
* Start and follow times end at the first matching poll of both systems.
  LMS navigation times end at the bridge journal entry and assume synchronized
  clocks. Each move checks SOAP writes and the edit counter. App selections
  require a single matching LMS mutation and no logged transport write.
* Clocks are sampled sequentially. The signed difference is LMS minus
  whole-second RelTime. A 1500 ms allowance includes rounding and query delay.
  LMS seeks also require a matching Exact Position journal entry.
* A natural transition checks the seek start and subsequent STMs, one natural
  navigation, no CLI selection, no sampled stop and agreement on the next row.
  Polling cannot establish acoustic continuity. Repeat and live speaker mode
  changes have no agreed success condition and are observations.
* The [Windows app captures](sonos-app-commands.md) guide cases 06
  (early Previous), 07 (double-click), 27 (late Previous) and 28 (paused drag).
  Case 28 records the paused LMS query separately from the position sent
  to LMS because the query can stay frozen until resume.

## Standalone real LMS attempts

`tests/test_storage.py` rotates five completed successes in
`$YENEY_TEST_CACHE/runs`. A run that never marks success after cleanup
keeps its text evidence in a unique sibling `failed/<attempt>` directory,
outside both rotation passes. The default cache is `~/.cache/yeney-test`.
After making the report, delete the reviewed attempt directories manually.

### Captured controls

Previous restarts the current row at or after a **supposed 3 second boundary**.
The captures bracket it at 1.8 and 9 seconds. Tests can force either choice.
Double-click sends the track seek and then Play 50 ms later. A paused drag
sends only the time seek. Queue edits, mute, volume and crossfade are local
imitation actions and are refused on the real-room interface.
