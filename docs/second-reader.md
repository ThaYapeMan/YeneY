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
Lossless inputs need different ways to locate a sample. A move made in LMS
still follows the LMS seek path.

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
