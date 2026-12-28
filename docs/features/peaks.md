# Waveform overviews

Waveforms draw from cached **peaks**, with sample columns at fine zoom (#83, #2118). The code is in `src/engine/peaks`.

- A file's peaks are the smallest and largest sample per channel over blocks of 256, 4096 and 65536 frames: three levels, each built from the one before (`PeakBuilder`). They are 16-bit, with full scale at 32767; minimums round down and maximums up, so a peak always contains its samples. A one-hour stereo file at 48 kHz has about 5.7 MB of peaks.
- **Peak files** (`<audio file name>.gbpeaks`) are stored **next to their audio file**, so they move with the project folder and need no clean-up. Where that folder can't be written (a read-only sample library), they go to the per-user cache folder (`%LOCALAPPDATA%\GNUbase\peaks`, `~/Library/Caches/GNUbase/peaks` or `~/.cache/gnubase/peaks`), named after the file plus a hash of its path. Peak files are never committed (`.gitignore`).
- The binary format is versioned and little-endian: a header (magic, version, channels, sample rate, frames, the audio file's stamp and path), a level table and the levels' values. It is written to a temporary file and renamed, so no reader sees half a file (on Windows, where a reader has the old file open, a rename with POSIX semantics or, failing that, moving the old file aside first; a failed replacement names its cause, the system's error mapped to the C library's, #1446; the replacement, its rollback and its clean-up decode the source, destination and aside paths from UTF-8, so non-ASCII file names work, #1528); temporary files a crash left behind (older than ten minutes) are removed by the cache's worker, in the cache folder and in each audio file's folder. The reader checks the file's size against the header before it reads the values, so a file of another version or with a wrong size, however large, is ignored and generated again. Files with more than two channels have version 2, the others version 1: surround peaks from before #3117 may have the channels of Ogg Vorbis and AAC files in the codec's order, so they are generated again.
- A peak file is valid only for the audio file it was made from: its **stamp** is the file's size, its modification time (nanoseconds since 1970 on every system, so a folder shared between systems keeps its peak files) and an FNV-1a hash of its first 64 KiB. Loading compares all three. Every `media.peaks` query compares the size and time (one `stat`), so a file changed while the project is open gets new peaks.
- The **peak cache** (`PeakCache`) belongs to the engine. After every command, once the command's own events are sent (so `media.added` comes before `media.peaksReady`), it compares the render snapshot's media files with its own: for a new file, its background worker loads the peak file, or generates the peaks from the audio file in chunks and writes the peak file. A removed file's generation stops at the next chunk. It reports `media.peaksProgress` (at most every 5 %), `media.peaksReady` and `media.peaksFailed` to every client (`Engine::broadcast`). A file that failed is tried again once it changes or appears: one that exists but can't be read keeps its size and time, so it isn't tried on every query.
- `media.peaks {media, start, frames, pixels, channels}` returns min and max columns from the coarsest level that still has a peak per column, so a view costs a few peaks per column at any zoom and any length: a few milliseconds for a one-hour file (`[slow]` test in `tests/peaks_tests.cpp`). Positions are in the file's sample frames, like audio event offsets. `frames` defaults to the rest of the file from `start`, `channels` to all of them; pixels times channels is at most 262144, so a file with many channels can't make a huge result. The query copies only the peaks its columns read while it holds the peaks' lock, and computes the columns after, so a recorder's `append` never waits for it. While peaks are generated, the frames done so far have columns. `media.peakStatus` reports each file's state.
- **Recording** appends to peaks as the file grows: `PeakCache::record` takes the file's temporary media id and returns
a `PeakRecorder`, whose `append` the disk thread calls with each block it writes, announcing `media.peaksProgress` as it
grows, and whose `finish`, once the file is closed, makes the peaks ready and leaves hashing the file and writing its
peak file to the cache's worker. `media.peaks` and `media.peakStatus` answer under that id while the recording runs, and
the cache drops it once the recording lands in the project or fails. Queries read the growing peaks meanwhile. Peaks
never touch audio threads. `Recorder` makes the recorders for each track's files and feeds them what it writes,
including files a 4 GB split starts (`tests/recording_tests.cpp`).

`audioFile.peaks {file, start, frames, pixels, channels}` draws the previewer's waveform of a file on the disk that
needn't be the project's ([media-rack.md](media-rack.md), reference manual pp. 783-784): the same sample columns over
the span as `media.peaks` at fine zoom, without writing a peak file. It returns a cancellable background job of kind
`audioFile.peaks`, which reads the whole span in 4096-frame blocks and whose result, with the columns, comes with
`job.finished`; a client that no longer shows the file cancels the job. A loop of slices (.rx2, .rex, .rcy) is decoded,
its slices one after another as the import writes them. `available` says how many frames the columns cover, and
`frames`, `sampleRate` and `channels` describe the file.

## Drawing

Below 256 frames per column, `media.peaks` reads a ready audio file over the requested span and returns exact sample
minimums and maximums with `level: 1`. Subsample zoom repeats each sample only over its own columns. Channels retain
their requested order, NaNs count as silence when no other sample is present, and columns beyond the file are zero.
Reads run on the command thread in 4096-frame blocks outside the peak cache's locks. The 65536-column limit bounds each
fine query to fewer than 16777216 source frames; its buffers hold only a block and the output columns. Coarser queries
and recordings continue to use the peak levels. Fine queries share one reader per file, which the peak worker closes
once none came for a second: on Windows, closing a file that the system still writes back to disk can take 100 ms (a
file that was just written or copied), which would stall the command thread at every query. CI's Windows runners
showed such stalls every second or two for many seconds after writing 345 MB.

`tests/peaks_tests.cpp` compares fine columns with direct sample scans, including subsample zoom, partial cached blocks,
channel selection and the file end, and checks `audioFile.peaks` on a WAV file and a loop of slices, over spans and past
their ends, a file longer than 16777216 frames, and a cancelled job. It also checks that a recording's peaks grow with
every append, announce `media.peaksProgress`, and answer under the recording's temporary media id until the recording
lands or fails. `tests/sampler_ui_tests.cpp` and `tests/sampleeditor_ui_tests.cpp` check waveform variation below the
finest cached level in the real views.

The event display ([event-display.md](event-display.md)) draws each audio event's waveform from `media.peaks`, as one more client of the engine API (`ui::EventWaveforms`, `src/ui/eventwaveforms.h`):

- A container `.waveforms` over the event lanes holds a `<waveform>` ([canvas.md](canvas.md)) per audio event around the view: the view and one view's width and height on each side, as the canvas elements build. Events further away have no element, so a project's thousands of events cost only those near the view. Each element lies over its event's lane, spans the event area with the lanes' `start` and `scale`, and has the attribute `media`, so MCP's `ui_dom` shows which file it draws.
- It asks `media.peaks` for the part of the event around the view, one column per pixel, and asks again when the zoom or
the dp ratio changes (a window moved to a monitor with another scale, or another UI scale), when the view leaves that
part, and on `media.peaksProgress` and `media.peaksReady` for the event's file, so a waveform fills in while its peaks
are generated (and, with #2709, while recording under the take's temporary media id). View updates that show the same,
such as auto-scroll's while playing, ask nothing: the asked part's ends are kept as computed, so rounding can't make
them miss the event's end. A waveform keeps its columns until the next ones arrive, and keeps them across project
changes that don't move its event.
- Each waveform has at most one `media.peaks` in flight (#390). What the view needs meanwhile, such as the scale of every mouse move of a zoom drag, is asked once the answer is in; the answer is shown only if the view still shows what it was asked for, at that zoom. So a fast zoom drag over many audio events queues one query per waveform on the engine's command thread, not one per mouse move.
- Once a file's peak file exists, a one-hour event draws at once: the `[slow]` test in `tests/eventdisplay_tests.cpp` adds one and waits for its whole waveform, which took about 30 ms in a local Debug build, loading the peak file included.

Checks: `tests/eventdisplay_tests.cpp` adds a real audio file and an event playing part of it, and compares the waveform's columns with `media.peaks` at two zoom levels, over the event's lane and on its timeline; scrolled away the event has no element, and undoing it removes its waveform. With `EngineBinding::waiting`, the count of the UI's commands still waiting for their results, it checks that views showing the same ask nothing, even where the rounding of the asked part's end would miss the event's end, that many zoom steps keep one query per waveform in flight and end with the final zoom's columns, and that a monitor scale of 2, or a UI scale of 2 on a monitor of scale 1, asks for twice the columns. A new dp ratio alone, as from the UI scale, leaves the pixel size as it is, so RmlUi sends no Resize; the shell sends it to the window's documents then (`Shell::refresh`).
