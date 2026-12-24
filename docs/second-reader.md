# Moving ahead while a track is being converted

Untrodden route: nobody else does this

When you start a high-rate FLAC track, YeneY converts the samples in order
and stores them as it goes. Drag the playhead well ahead in the Sonos app
during the first few seconds and the speaker may ask for a part that has
not been converted yet. The speaker still has the same address, file size
and clock.

For a fixed FLAC row, YeneY checks the first audio block the speaker asks
for. If it is stored, the whole request uses the store. Otherwise a second
reader can download the same track from LMS near the requested time.
Each connection has its own reader. It finishes that request even if the
store catches up. The original conversion continues, and only that conversion
writes to the store or counts playback.

## When the result is predictable

The bridge must be reading an original FLAC file from sample zero with a
known sample count. The converter must start on its own sample grid.
A tail from the preceding track, a fade, a crossfade or conversion joined
to another track can change the samples. Those rows keep waiting for the
store. A fixed ReplayGain uses the same gain function in both readers.
Packed files and WAV rows keep their existing readers. WAV, AIFF and Apple
Lossless inputs need different ways to locate a sample.

## Moving in LMS

LMS stops its old stream and starts another near the target. For a plain
fixed row, the bridge checks the source token, LMS track id, rate and
that the position is inside the track. It can keep the row even when the
stored audio ends before the target. The speaker gets one time seek.
Its address and full duration stay the same. A drag back below the LMS
offset sends LMS a time command. Its reply binds the clock to the same
row without moving the speaker again.

The new LMS stream is decoded and counted for timing. The bridge keeps
the file it opened by track id as the source for the stored audio.
When the old download stops, a writer restarts near the first missing
sample, warms up the filter and skips the part of the block already
stored. More moves share this writer. It finishes at the sample count
from the original header. The store then packs the row as usual.
The next track gets its normal turn once production and sealing finish.

The log gives the occurrence, target, result and reason for a move.
The tests hold back the original download, move once or three times and
compare the entire fixed file and its packed copy with an uninterrupted
run at four high rates. They also check the speaker and LMS clocks,
the next start and shutdown during a download.

## A file rewritten while it plays

The bridge treats the file it started with as the same file until the
track ends. If you save new tags or replace the file on disk while it
plays and move within it, the track may play wrong audio once. Starting
the track again puts it right.

## How the bytes match

A time request can land on either side of the requested sample. YeneY asks
150 ms before the first sample the filter needs and checks the first decoded
frame's sample number. If it lands late, YeneY doubles the lead, up to four
requests in total. A failed download or four late landings send the request
back to the store at the same block.

The reader restores the file's FLAC stream information when LMS omits it.
It decodes the preceding samples the filter needs, applies the normal
converter, gain and sample rounding, and gives each output block its real
number. The speaker can begin partway through a block. Closing the connection,
retiring the row or stopping the bridge ends the reader.

The queue log records eligibility and one summary per reader, including
the lead, attempts, first response and first audio times, block count and
ending. The byte test compares HTTP ranges against a full conversion at
six input settings, including the last partial block. The app test holds
the original download, drags the playhead and checks the audio, clocks,
queue and next track. It also checks overlapping requests and late replies.
