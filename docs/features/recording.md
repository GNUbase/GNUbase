# Audio recording

Recording audio onto record-enabled tracks (#96, reference manual pp. 335–346). It builds on how input is placed and
monitored ([latency-and-monitoring.md](latency-and-monitoring.md)); MIDI recording ([midi-recording.md](midi-recording.md)) shares record enable, the
transport's record state and the record mode setting.

- **What records.** An audio track records while the transport records (`transport.record`, the transport bar's and the
  Transport menu's Record) if its record enable button is on (`channel.set` with `recordEnable`), the track is enabled
  and it has an input that plays: an input bus, an external input or the talkback of the control room
  ([control-room.md](control-room.md)), or an output bus, group or effect channel, whose audio it records to record a
  downmix ([routing.md](routing.md)). It records what its input plays, not its channel, so monitoring, the
  fader and plugins never change what is recorded. Each channel of the track's file records the channel of what its
  input plays with the same number, the source's after its fader, or a mono track the one channel of its input bus that
  it takes (`inputChannel`, #2912); input-bus Pre/EQ/Strip settings and its inserts are printed into the file (#636,
  #3045). A source with fewer channels gives the others its last one, so a mono input fills both channels of a stereo
  track. The tracks are those armed when recording starts; arming one during a recording takes effect with the next one. While a recording runs, and until its last input has come in, what the graph feeds its tracks stays on the
  graph channels it started on, whatever is armed, disarmed or removed meanwhile (`AudioEngine::recordSources`): other
  tracks' sources go onto free ones, and a source that is removed feeds silence (#2998). Disarming every track ends the
  recording there; disarming them right after a stop doesn't cut off the input still on its way.
- **Where each frame goes.** The audio thread places input as `audio.captureInput` does: an input frame belongs where
  the transport played the frame the record offset before it, and it is recorded only if the transport recorded then
  (`PlayedPositions::recordedAt`). So input still on its way when recording stops or punches out goes into the take, and
  input that comes back after a cycle jump goes to the lap it was played in. Processed input-bus feeds already incurred
  the device latency and use the same frame as the raw input, later by the bus's own latency, its sections' and its
  inserts' with `adjustRecordLatency` on. Feeds from output busses or channels arrive where the transport plays them,
  without the device latency: the audio thread keeps it the record offset as well, and reads it back from there, so a
  take of a channel or an output bus holds what the source played where it played it, as a take of a device input does.
  The acceptance test records a ramp through the dummy device's loopback, with latency, and finds it in the file at the
  very sample it was played (`tests/recording_tests.cpp`), and does the same with a group channel and with an output bus
  as the track's input. With `adjustRecordLatency` on (the reference's Adjust for Record Latency,
  [latency-and-monitoring.md](latency-and-monitoring.md)), the main mix's path latency shifts takes earlier, so a take
  lines up with what the performer heard; `tests/recording_tests.cpp` records a group channel through a limiter's
  look-ahead with the option on and off.
- **Off the audio thread.** The audio thread copies each block's input (all device input channels and the graph's 16,
  interleaved) into a chunk taken from a pool allocated when the device opens, and hands it with its device frame and
  project position to the recorder's disk thread through lock-free queues (`Recorder` in `src/engine/audio/recorder.h`).
  The graph channels hold what the graph feeds the tracks that record a processed input bus, a channel or an output bus,
  shared by tracks recording the same source: at most that many source channels use processing at once
  (`Recorder::g_graphChannels`). A processed input bus that does not fit falls back to its mapped device ports, without
  the bus fader or sections, so every connected input still records audio. An output bus or channel source that does not
  fit still records nothing. The engine logs capture overflow when the setup changes, including that device inputs fall
  back without processing. Input busses that have not used processing in this project keep the direct device-input path,
  which uses no graph capture channels; after processing has been used, graph capture stays for this project so ramps
  and tails finish without changing a recording's feed. A processed input child also prints its parent's processing. It
  sends chunks only while some track is armed. A block that finds no free chunk is lost and counted; if a later chunk
  shows that the take just went on, the gap is written as silence, so the take keeps its timing. The disk thread polls
  every 2 ms while a track is armed or records, since the audio thread can't wake it; the pool holds over a second of
  input. Otherwise only MIDI input for the retrospective buffers comes, and it polls every 50 ms (a new setup wakes it);
  without a device it sleeps until one opens (#531). An offline render (`audio.render`) makes the blocks much faster
  than a device: before each block it waits for the disk thread once half the pool is in use
  (`Recorder::waitForChunks`), so a recording made offline of any length loses no input. What the next recording records
  and where (`Recorder::setup`) is numbered when the engine hands it over, not applied: each chunk carries the latest
  number, and the disk thread applies a setup when a chunk sent after it comes, or when it finds none. So a recording
  that the audio thread started before keeps the setup it started with, and handing a setup over never waits for the
  disk thread. The disk thread lists the folder and creates a recording's files without its lock, so
  `midi.insertRetrospective` and `midi.clearRetrospective` don't wait for that either; the chunks behind the one that
  started the recording wait meanwhile, and so do a device change and the engine's end. Those two commands handle the
  chunks that came in only up to one that starts a recording, which they leave to the disk thread (#1356).
- **Files.** The disk thread writes one file per track, named after the track (`Audio 1.wav`, `Audio 1-2.wav` if that is
  taken; characters that file systems refuse become `_`, and `_` follows a name that Windows reserves for a device,
  whatever its case and extension: `CON_.wav`, `lpt1_.take.wav`), into the project's media folder `Audio`; an unsaved
  project made in no project folder records into `Recordings` in the settings folder (the temporary folder without one; `unsavedMediaFolder`,
  where its imported MP3 and Ogg Vorbis files are converted too, [file-import.md](file-import.md)), and its files are
  referenced from there until it is saved: `project.save` then copies them into its media folder as a job and points the
  media at the copies as an undo step of its own (#611), as it does with the files the project rendered, flattened and
  froze meanwhile. When the project is closed without saving, its recordings stay in that folder, as do its converted
  imports (#611). One save's copies at a time: a save while they run starts none, and a project saved into that folder
  itself copies nothing. Without a settings and a temporary folder, or when the folder can't be made, the recording
  fails with `recording.failed` once and writes no file. A name that differs only in case from a file in the folder, or
  from another track's, counts as taken on every file system, also on those that tell them apart, so that the files can
  be copied to one that doesn't (`createFreeFile`). One listing of the folder when a recording starts finds the free
  names of all tracks; a file made after it is still found when the file is created, and a file whose name can't be read
  as text (an invalid UTF-16 name on Windows) doesn't count. The format comes from one function, `recordFormat`: the
  project setup's record file type and bit depth ([project-setup.md](project-setup.md), p. 342) at the project's sample
  rate, read when a recording starts. Wave and Broadcast Wave files end in `.wav`, AIFF in `.aif`, FLAC in `.flac`. A
  Broadcast Wave file has a bext chunk with the Broadcast Wave strings of the preferences (p. 1615): the description
  `audio.broadcastDescription`, or the track name while it is empty, the author `audio.broadcastAuthor` (GNUbase by
  default) as its originator and the reference `audio.broadcastReference` as its originator reference, each cut to its
  field's 256 or 32 bytes between two UTF-8 characters; then the local date and time the recording started, and as its
  time reference the position of the file's first frame (pre-recorded input included) plus the project's start time, in
  samples since midnight. The time reference doesn't wrap at midnight: a file that starts past 24 h counts on, as the
  64-bit field allows, and a pre-record that reaches back before 0:00:00 gives 0. Wave and AIFF files carry the same
  three strings as text (p. 1615: "not only Broadcast Wave files"), the description again the track name while it's
  empty: a Wave file in its LIST INFO chunk as ICMT, IART and ISRC, an AIFF file as its NAME, AUTH and ANNO chunks
  (`FileText`); an empty string is left out. File names are cut to 200 bytes in the same way, so a long track name still
  fits the file systems' 255. A file is complete once the recording ends; after a crash the frames written so far are in
  it, as the reference describes (p. 347): until a WAV or AIFF file is closed, its RIFF or FORM size and its data or
  SSND size are 0xFFFFFFFF, which readers take as "up to the end of the file", and a FLAC file's STREAMINFO has no
  sample count, for which the FLAC reader counts the frames that decode. A writer opens its file for others to read
  along. A Wave file larger than 4 GB (p. 1615) becomes RF64 when it is closed, or with the preference
  `audio.waveOver4GB` `split` (Record > Audio, When Recording Wave Files Larger than 4GB: Split Files) goes on in a new
  file, named as a second file of the track (`Audio 1-2.wav`), which FAT32 needs. An AIFF file can't be RF64, so it is
  always split at 4 GB. The writer refuses the write that would pass 4 GB with `AudioFileFull`, less the pad byte that
  closing adds to a file of odd size, and the recorder writes that block into the next file; a next file that can't be
  created or written is removed again (#2096). Each file lands with the parts of the takes in it, as events of their
  own, so a take that the split cuts becomes two events that meet (#580); the piece in the next file says so with
  `continues`. `recording.add` takes a track's files as one recording: the record mode's cuts and the takes' lanes cover
  the takes of all of them, the two pieces of a cut cycle lap share a lane, and the clips' regions are numbered by lap
  across the files (#2102). A Broadcast Wave file's time reference counts on from the file before. A write that fails
  otherwise ends the file there. The recording fails for it once (`recording.failed`), the other tracks record on, and
  the file still lands, with its takes ending where the file ends (#580). Tests: `tests/audiofile_tests.cpp` (a file
  that was never closed), `tests/recording_tests.cpp` (formats, the Broadcast Wave chunk and the time reference, the
  text of Wave and AIFF files, a full file that goes on in the next one, `audio.waveOver4GB` `split`, the lanes and
  regions of a cut lap; `detail::setFileSizeLimit` lowers the 4 GB for them).
- **Record folders per track** (p. 343, #3373). Set Record Folder in the track list's context menu
  (`track.setRecordFolderSelected`) asks for a folder in the OS's dialog and sets it for all selected audio tracks, one
  undo step: `track.set` with `recordFolder`, empty for the project's folder. A folder inside the project's folder is
  kept relative to it (`Audio/Speech`), so it goes along when the project is saved elsewhere or moved; another one is
  kept as it is (`ProjectModel::recordFolder`). One that is another system's path, such as `D:\Takes` on Linux or
  `/mnt/takes` on Windows (`files::isForeignPath`), stays in the project, but the track records into the project's
  folder. It is made when a recording needs it. If that fails, or the file can't be
  created there, as on a drive that isn't connected, `recording.failed` says so and the track records into the project's
  folder, so that the take isn't lost. Names are free per folder. Files in folders outside the project stay there when it
  is saved, as imported ones do. Tests: `tests/recording_tests.cpp`, `tests/tracklist_tests.cpp`.
- **Takes.** A file holds everything recorded from the start of the recording to its end. Each run of consecutive
  project positions is a take: a cycle lap, or what was recorded between punching in and out (`transport.record` with
  `record: false` or a punch out at the punch out position ends a recording, and recording again or a punch in at the
  punch in position starts a new one, see [playback.md](playback.md)). A punch out that a cycle punches in again
  after, with `punchIn` on and the punch in position between the locators, doesn't end the recording (p. 337): the lap
  punched in again goes on in the same file as a take of its own, until `transport.stop`, `transport.record` with
  `record` false, the cycle or punch in being switched off, or a locate past the right locator while punched out. Such a
  punch in takes the audio pre-record and the MIDI catch range again, as the one that started the recording did. When
  the recording ends, the engine runs `recording.add` with each track's file and takes, one undo step named Record: a media file and a clip per file, and an
  audio event per take at its position, playing its part of the file. `recording.added` announces the media files, clips
  and events; a file that can't be created or written is announced with `recording.failed` and its reason, and the
  others go on. Undo removes the events, clips and media files; the files stay on disk. The takes come after
  `transport.stop` or a punch out has returned, once the input still on its way has come in: a client waits for
  `recording.added` before `project.save`, or the project is saved without them, and `project.load`, `project.new`,
  `project.revert` or `project.close` before it drop them (#546, the command descriptions say so). `recording.added`
  follows unless no file could be written, which only `recording.failed` reports. A recording that adds nothing, because
  its project is no longer open or all its tracks are gone, leaves the project unmodified, without an undo step. A
  recording belongs to the project it was started in (`project.revision`'s `project`, which `recording.add` gets as
  `project`): if another project was opened meanwhile, nothing is added and `recording.failed` says so, and a track
  removed while it recorded is skipped with `recording.failed` while the other tracks' takes are added.
- **Ending a recording first.** `recording.finish` stops the transport if it records, counts in or will punch in, waits
  until the input still on its way has come in and the files are closed, and returns with `recording.add` queued, so the
  client's next command finds the takes in the project. While the device stands, no more input comes: the recording ends
  with what did. It gives up after ten seconds (`finished` false), and a locked recording needs `confirmed`. The UI sends
  it before everything that asks about unsaved changes and before a signal's auto save, so that quitting, closing or
  replacing the project doesn't lose the running take (#3289, [project-files.md](project-files.md)); the reference manual
  doesn't say what the reference does then.
- **Lost input** (#3288). A block that finds no free chunk, as the disk thread fell behind by more than the pool holds
  (over a second), is lost: silence takes its place if the recording goes on. Once the recording ended,
  `recording.inputLost` tells how much its tracks lost (`frames` and their `seconds` of audio, `midiEvents`), and the log
  has it too. Input that comes while nothing records isn't counted; `midiEvents` does include the input of MIDI and
  instrument tracks that only monitor, as the audio thread hands over the input of them all. The UI shows it, and every
  `recording.failed`'s reason, in the main window (`ProjectFiles::recordingProblem`): one message, which what follows
  joins until the user closed it.
- **Losing the audio device**, or its input to another one, as when the system's default input changes, ends a
  recording: the take up to then is kept, and nothing records from the new input, the fallback device or once the device
  returns until recording starts again ([audio-devices.md](audio-devices.md), #2952). Tests: `tests/audio_tests.cpp`,
  `tests/recording_tests.cpp`, `tests/transport_tests.cpp`.
- **Waveform while recording** (#2709). While a recording runs, the disk thread appends each block it writes to its
  file's `peaks::PeakRecorder` (`PeakCache::record`), so `media.peaks` answers for the growing file under the temporary
  media id the recorder reports. `recording.get` returns the recording in progress, and the recorder broadcasts
  `recording.changed` as the takes grow (at most every 2048 frames) and when a take starts; each track lists its files
  with that id, path, channels, sample rate and takes, in the same positions and offsets `recording.add` uses. The event
  display draws those takes on their tracks with their growing waveforms, for normal, punch-in and cycle recordings,
  without putting events into the project; `recording.added` or `recording.failed` ends them and the project's own
  events take over, or `recording.changed` without tracks if Re-Record threw the recording away. Tests:
  `tests/recording_tests.cpp` (growing takes and peaks, cycle and punch-in takes) and `tests/eventdisplay_tests.cpp`
  (the growing take and waveform in the display).
- **Audio record modes** (p. 345). `transport.set` with `audioRecordMode`, which `transport.get` reports and the
  Transport menu's Audio Record Mode sets, decides what happens to the unlocked events of the track that the takes
  overlap: `keepHistory` (the default) keeps them, and the newest event plays where they overlap; `cycleHistoryReplace`
  cuts them out where each take overlaps them, before adding any take, and keeps every lap; `replace` cuts out what each take overlaps,
  also of the takes before it, so of a cycle recording the last lap stays wherever laps overlap. Cutting out splits an
  event at the take's edges and removes what lies inside, as `event.split` and `event.remove` do. Locked events stay.
- **Locked tracks** ([track-lock.md](track-lock.md)) record nothing: `transport.record` is refused while one of them is
  record-enabled.
- **Audio pre-record** (p. 346). The user setting `audio.preRecordSeconds` (0 to 60, 0 by default) keeps that much of
  the armed tracks' input from before recording starts, while stopped or playing, on the disk thread, and puts it at the
  start of the file. It keeps only the input channels that the armed tracks record, so its memory grows with them, not
  with the device's inputs. This includes processed input busses and feeds from output busses and channels; arming
  another track or changing the captured ports starts it afresh. If it can't be allocated, there is no pre-record and
  `recording.failed` says so; recording works as without it (#531). The event starts where recording started, with its
  offset after the pre-recorded frames, so resizing its start to the left brings them out. Input from before a gap (a
  lost chunk, a new device) isn't kept.
- **Lock Record** (#104, p. 356) keeps a recording from ending by accident. `transport.set` with `lockRecord`, which the
  Transport menu's Lock Record and Unlock Record set, turns it on and off; it stays on for later recordings until it is
  turned off. The key commands editor lists both in the transport area without default keys, as the reference does
  (#645). While it is on and the transport records, `transport.stop`, `transport.toggle` and `transport.record` refuse
  to stop or punch out unless they get `confirmed`, and their reason says which they refused; playback that doesn't
  record stops as usual. The check reads the audio thread's state (`Transport::recordingNow`), so a stop just after the
  punch in at the punch in position, before the command thread has taken it over, is refused too. The audio thread
  ignores the automatic punch out at the punch out position, so with `audio.stopAfterPunchOut` playback doesn't stop
  there either. In the UI, a stop, Start/Stop or Record that the engine refused this way opens
  `resources/ui/lock-record.rml` (`app::AppUi` hears the refusal with `EngineBinding::onResult` and checks
  `transport.get`) in the window whose key, button or menu item sent the command (`KeyCommands::sentFrom`, kept by
  request until its result is in, #645, #2096), so a refusal in a mixer or editor window of its own asks there, and in
  the main window for a command from elsewhere, such as UI Lua; it asks to confirm what was refused: Stop sends
  `transport.stop` with `confirmed`, Punch Out `transport.record` with `record` false and `confirmed`, so playback goes
  on; Cancel goes on recording. Tests: `tests/transport_tests.cpp` (the punch out ignored for any block size, the
  commands, a stop right after the punch in, punch points locked and unlocked) and `tests/lockrecord_tests.cpp` (the
  menu and the dialog in the app's UI).
- **Remaining record time** (#104, p. 356). `recording.remainingTime` divides the space available on the disk of the
  record folder (the nearest folder above it that exists, while it doesn't yet) by what the tracks that would record
  write a second: the project's sample rate times the record bit depth's bytes times their channels, uncompressed,
  so a FLAC recording lasts longer. With record folders per track (#3373) it is the time of the disk that is full first:
  the folders on one disk (`DiskSpace::Disk::id`) fill it together (`firstFull`), and a
  track whose folder's disk can't be read, as on a drive that isn't connected, counts to the project's folder, where it
  then records. It is null while no track would record (record-enabled, enabled, with an input
  bus). The disk is measured on a thread of its own (`DiskSpace`, #645), so a slow or unreachable record folder, such
  as one on a network drive, doesn't hold up the engine's commands: the command starts a measurement and answers
  with the folder's last one at once; only while the folder has none yet does it wait a quarter of a second for it,
  and `seconds` and `availableBytes` are null while there is none. It starts no second measurement while one runs. Tests: `tests/statusline_tests.cpp`. The
  status line shows it, and the Max. Record Time window ([status-line.md](status-line.md)).

- **Common record modes** (#2893, pp. 339-340), transport settings that the Transport menu's Common Record Modes sets.
  `transport.set` with `recordMode` decides what Record (`transport.toggle` with `record`, `transport.record`) does
  while a recording runs: `punchInOut` (the default) punches out, `reRecord` throws the recording away and starts it
  again from where it started, with the pre-roll and the count-in. The command thread sends a stop that discards
  (`Transport::stop`) and a record request with the position; the audio thread counts the discard
  (`TransportBlock::discards`), and the recorder ends the recording there (`Recorder::Chunk::discard`) and records
  nothing more of its input still on its way. Nothing of it lands in the project but its files, which stay in the pool:
  `recording.add` with `discarded` adds them as media files and clips without an undo step and announces
  `recording.discarded`. While Lock Record is on, Re-Record needs `confirmed`; the dialog that asks offers to punch out.
  Record during a count-in or while the recording waits for its start still cancels it.
  `recordStart` decides where a recording from stop starts: `cursor` (the default: where the start mode starts
  playback), `leftLocator` (the left locator, or the punch in position with punch in) or `selection` (the start of the
  selection that `transport.setSelection` tells; refused without one). Tests: `tests/recording_tests.cpp`,
  `tests/mainmenu_tests.cpp`.

## Not yet

Moving undone recordings' files to the pool's trash.

## Checks

Tests in `tests/recording_tests.cpp` check processed input-bus recording with and without device latency, through its
inserts with their latency compensated, two tracks sharing its source, gain ramps when settings return to defaults,
processed input/output bus pre-record history, and that a recording of an unsaved project stays in `Recordings` when it
closes without saving (#611). The capture-limit regression arms 24 mono input busses, with lowered faders or changed Pre
gain, and checks that every track records audio: processing for the 16 sources that fit and raw device input for the
rest. They also check that a recording's growing takes and peaks can be read through `recording.get` and `media.peaks`
while it records, that `recording.changed` reports cycle and punch-in takes, that `recording.finish` returns with the
takes in the project, with the device running, standing and with Lock Record on, and, with a disk thread that is held,
what `recording.inputLost` tells and that a MIDI recording whose end found no free chunk ends where it ended.
