# Ableton Link

GNUbase shares its tempo, its beats and the transport's start and stop with other applications and devices on the local
network through [Ableton Link](https://github.com/Ableton/link) (#1853). The reference manual has nothing like it, so
this feature is GNUbase's own. It is off until the user switches it on. The code is in `src/engine/audio/linksync.cpp`
(what the project does with the session) and `linksession.cpp` (the only file that includes Link, `ext/link`).

## Commands and settings

- `link.set` switches Link (`enabled`) and its start/stop sync (`startStopSync`) on or off: the user settings
  `link.enabled` and `link.startStopSync`, so they stay after a restart.
- `link.get` returns both, how many `peers` the session has, and its `tempo` (null while Link is off). `link.changed`
  announces them whenever one changes.
- `link.update` and `tempo.follow` are the engine's own: Link's threads post the first when something changed, which
  takes it over on the command thread, and the second gives the project the session's tempo.
- The transport bar's Link section, hidden by default, has the switch, labelled Link as Link's guidelines ask, and the
  number of peers. The Transport menu has Ableton Link and Ableton Link Start Stop
  Sync.

## Tempo

A session has one tempo, and while Link is on the project plays at it, in fixed tempo mode.

- **Joining** a session that has peers never changes its tempo: the project takes it over, also when another project is
  opened. Alone in the session, the project keeps its tempo.
- **From then on** a new tempo goes to the other side, whoever set it: `project.set` `tempo`, Tap Tempo, undo. What the
  session changes in the project is no undo step (`CommandContext::markUnrecorded`), but it is a change to save.
- **The tempo track** is bypassed: tempo track mode goes off, at the tempo at the cursor, and so it does when it is
  switched on or a tempo track is imported while Link is on. Its events stay, for later.
- Link counts whole microseconds per beat. A tempo that comes in gets the fewest decimals that mean the same, so that
  a peer's 120.5 doesn't become 120.50007, and tempos that Link can't tell apart don't go back and forth. Link's tempos
  are 20 to 999 BPM: a slower project joins at 20, and goes to 20 when a slower tempo is set.

## Beats

With peers, bars line up: where a bar begins here, one begins there. Link's quantum is the length of the bar at the
playback position, in quarter notes.

- **Starting** (`transport.play`, a recording from stop) waits until the session's bar is where the start position is in
  its own, up to a bar: `Transport::hold` keeps playback at its start, and it plays from the exact sample. A count-in
  comes before that moment. It starts with a block, so up to a block of silence comes between it and the start. A locate
  or a new pre-roll before that moment works it out again.
- **While playing**, playback moves to the nearest place in the session's phase once it is more than 3 ms off
  (`LinkFollower`): after a locate, a cycle that isn't whole bars, a jump of the session. Playback runs at the audio
  clock's speed and is never resampled, so drift between that clock and the computer's adds up, by a few milliseconds a
  minute, and is corrected this way too. After a tempo change playback goes on from the beat it had come to.
- A move waits for the audio tracks' disk streams, about half a second, as following MIDI timecode does (`CuedChase`,
  [sync.md](sync.md)). In arranger mode it goes along the chain.
- A move is no locate (`Transport::moveAlong`): Return to Start Position on Stop still goes back to where playback
  started, and a playback's end, a post-roll and a record start or punch in ahead stay where they are. A move that would
  jump over one of them, or out of the cycle, waits: in a cycle for the next lap. So a cycle that is shorter than the half
  second a move takes to cue is never moved. Nor does a move go back over the right locator or the punch in once playback
  is behind it: it waits until it ends up behind that point.
- Playback isn't moved while it records, and not while it follows MIDI timecode, which then decides where it is.
- **Alone** in the session, playback starts at once and is never moved. The session takes over its beats instead, so a
  peer that joins finds them, and playback goes on without a jump.

Beats are compared where they are heard: at the block's time plus the output latency. Blocks don't come at even times,
so the times are smoothed over the last blocks, anew when the device starts or the times jump.

## Start and stop

With start/stop sync, `transport.play`, `transport.stop` and a recording from stop start and stop the peers that share
it too, at the time playback starts here (after a count-in), and theirs start and stop the transport here as those
commands do. Exports, previews and other renders play the transport too, but tell nobody. Joining a
session that plays doesn't start playback, and a stop that nobody asked for (a post-roll, an arranger pause, a lost
device) stays here. When Re-Record starts a recording again, the peers play on and it starts in their phase. A locked
recording ([recording.md](recording.md)) goes on when a peer stops.

## Threads

Peer discovery and networking run on Link's own threads. The command thread is the only one that changes the session.
The audio thread only reads its phase (`captureAudioSessionState`, which neither allocates nor locks) and, alone in the
session, publishes where playback is for the command thread to hand over. Offline renders, exports and freezing never ask
the session (rule 6): they play the project at its tempo.

## Not yet

- Link Audio (`ableton/LinkAudio.hpp`), which the pinned Link has and GNUbase doesn't use.
- Link while the audio device runs at another sample rate than the project: tempo and start/stop are shared, but playback
  isn't kept in phase.

## Tests

`tests/link_tests.cpp`, with a network in memory (`tests/testutils/fakelink.h`): the phase in bars of several
signatures; readable tempos; a held start, a stop during it and a count-in before it, at their exact frames; playback
out of phase, drifting by 200 ppm, located, retimed, recording and alone, in blocks at exact host times; moves in a
cycle, behind one and behind a punch in, in a pre-roll and in a playback with an end; a start with peers to the sample,
also after the clock jumped or a locate. With an engine: the tempo both ways, undo, a tempo track, a new project, a
tempo that Link doesn't take; start and stop both ways, without start/stop sync and with it switched on later, after a
count-in; the beats of playback alone; an offline render that is the same with Link as without, and an export and a
preview that don't start the peers.
Two real sessions find each other on the network and share all of it. That test skips when they don't, as where multicast
is blocked, and on Windows runs only in CI or with `GNUBASE_NETWORK_TESTS=1`, because it opens the firewall's question.
`tests/rtcheck_tests.cpp` reads a real session's phase and follows one under the RT checker, and
`tests/transportbar_tests.cpp` has the transport bar's section.
