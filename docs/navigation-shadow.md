# Temporary navigation shadow

Each queue room keeps the last 64 navigation requests it can retain, dropping the oldest closed request first. The worker observes existing commands and replies. The shadow decides nothing. It cannot issue a command, poll a device, schedule a retry or wake the room. It excludes queue edits and volume.

A single matching open request explains an **echo**. A speaker row matching the next producer LMS started without a stop after its predecessor is **natural**. A press into that prepared row can look identical. Other changes are **news** for the reporting side and overtake its open requests. An unmatched request becomes unknown after five seconds, checked on subsequent activity. Multiple matches or a possible late reply are **unclear**.

The room prints four kinds of lines through its usual queue logger. Examples below omit the common `yeney: queue` prefix.

* An **overlap** counts one new request with a different cause from an outstanding one.
* An **unclear** report can match multiple open requests (`multiple`) or a past overtaken or expired one (`late`).
* A **differ** line records action on an echo or natural change (`old-acted`), or silence after news (`old-silent`). A difference alone does not establish a fault.
* **Totals** are cumulative since worker startup. Use the last snapshot for each room. The nine `done_ms` buckets have exclusive upper bounds of 10, 25, 50, 100, 250, 500, 1000, 2000 and 5000 ms.

```text
shadow overlap cause=10 sent=speaker.stop open_cause=9 open=speaker.seekTrack(1)
shadow unclear kind=late side=lms seen=lms.playlist-index(1)
shadow differ kind=old-acted verdict=natural seen=speaker.seekTrack(4) sent=lms.playlist-index(3)
shadow totals reports=17 echo=4 natural=3 news=10 overlap=0 unclear=0 differ=8 done_ms=1,2,0,0,1,0,0,0,0
```

Speaker rows are one-based. LMS indices are zero-based. Time targets are whole seconds. A label such as `seen=speaker.seekTrack(4)` describes the observed result, without claiming who caused it.
