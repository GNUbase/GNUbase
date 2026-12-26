# UI-engine binding

How the UI talks to the engine (#50): user actions become engine commands, and what the UI shows follows the engine's
events. The UI is one more client of the engine API, next to MCP and Lua, so it can do nothing they can't
(CLAUDE.md, rule 1). The code is in `src/ui/enginebinding.h`; the engine side is `engine::Client`
(`src/engine/engine.h`).

- **One client.** `ui::EngineBinding` owns an engine client named `ui` and is used on the UI thread only. The UI
  module links the engine's API, never its internals: no document, audio graph or command handler is reachable from
  `src/ui`, and the engine never depends on the UI (`gnubase_require_no_ui`).
- **Commands.** `send(command, parameters, done)` queues a command and returns at once; the UI thread doesn't wait for
  the engine, with two exceptions: a press in the event display waits up to two seconds for the answers that held
  actions wait for (`awaitHeld`, below), and a user script settles (`settle`, [scripts.md](scripts.md)). `done` runs
  on the UI thread with the result. A failed command without `done` is logged.
  `waiting(command)` counts the commands of that name still waiting for their results, so tests can check how many
  queries a view keeps open (queries don't show in `engine.commandLog`). `onResult(command, handler)` hears the result
  of every command of that name the UI sent, after the sender's `done`, for as long as its `Subscription` exists:
  the pool shows that way what its commands did, whether its toolbar or the Media menu sent them
  ([pool.md](pool.md)).
- **Gestures** (#716). `sendStep(gesture, what, description, commands, done, shown, merge)` sends a step of a value
  widget's gesture, a drag, wheel turns or a held arrow key ([widgets.md](widgets.md)), as a `history.transaction`
  merged with the gesture's other steps of the same merge name into one undo step (`merge`, below; `what` without one).
  The steps of one `what` (`mixer 3 channel 5 volume`) go one at a time: while one is in flight the next waits, and a
  newer step of the same gesture and merge name replaces the one waiting, so a fast drag sends its newest value
  whenever the engine has answered instead of piling up commands. Steps of other gestures and steps without one
  (gesture 0) are never replaced. A command sent with `send` that isn't a query sends the waiting steps first, so that
  an undo right after a drag undoes all of it.
- **Letting go** (#2873). While a gesture's steps change what automation can write, the engine takes their control for
  held. `endGesture` (for the value widgets `gestureEnded`, which reaches every binding) ends that with
  `automation.release`, in the last step if that still waits, else in a transaction after it with the same merge key, so
  a drag stays one undo step; no control waits for its answer. Commands without a gesture, sent with `send` or
  `sendStep` with gesture 0, are clicks and choices, which let go at once: the binding adds `released` to their
  `channel.set`, `bus.set` and `parameter.set`.
- **What automation plays** (#2874). The binding keeps the newest `automation.values`. `playing(channel, key)` gives the
  JSON to show a channel's or bus's key from, the played values or else the static ones, `playing(channel, target)` one
  parameter's played value, and `moved(channel)` the keys that the event being handed on changed, so that a view updates
  only their controls. A control that shows a played value moves from there, not from the static value, so the binding
  gives the first step of a gesture, and each click or choice, the played values of what it changes as `from`
  (`channel.set`, `parameter.set`): linked channels then move by as much as the control did. `playingSlot(slot)` is a
  quick control slot with its parameter's played value and `movedSlots(slots)` whether one of them moved, on whichever
  channel the parameter is (#2985).
- **Controls ahead of the engine.** Views read the project again after each undo step (or take its events, below), and
  an answer that the engine gave before it had a control's newest step is older than the control. `sending(what)` is
  true while a step of `what` is in flight or waiting; a view that shows an answer in its handler, such as the mixer,
  doesn't set the control then. `handed()` counts the results and events that `update` handed on; a view that shows an
  answer later, such as the inspector, which shows the event display's project in a step task, keeps the count with the
  answer and asks `ahead(what, read)`, also true when the engine announced the last step it took after it: with the
  step's first event, which comes before its result, or with the result if the step announced none, so that a view that
  takes the step's events is not behind the step (#1881). The project read after the last step's `history.changed` comes
  after that step's result, so the view shows the engine's value then. A refused
  step changes nothing, so the project read before it shows again. Values that other clients change (MCP, Lua,
  automation) show at once while no step of the control is under way; during a drag the widget itself keeps the drag's
  value until it ends. Each view begins its `what`s with a name of its own, `stepOwner(view)` (`mixer 3 `, `inspector 7
  `), so only the view whose control sends waits: the other mixers and the inspector that show the same channel follow
  each step the engine took, also during the drag. A control's steps leave nothing behind: the record of them goes away
  in the `update` after the one that handed on a project read (`project.get`) sent after its last taken step, such as
  the one after that step's `history.changed`, once no other project read is out (#746), so a session keeps no entry for
  every channel and parameter a gesture touched. A failed read is none, as the view that sent it still shows its older
  one (#1370). Until then a view may have no read newer than the control, and one that shows an older read again, such
  as the inspector after a track change, shows the value that the control sent last (#1305). `sendStep`'s `shown`, after
  `done`, is that value, and the record keeps it: `shown(what, read)` returns it while the control is ahead of `read`,
  and it goes with the record (#1471). A view that shows several channels or events in the same control asks for the one
  it shows, so back on a dragged track the field shows the drag's value, not the other track's (#1421): the inspector's,
  the sampler panel's and the drum machine panel's step keys name the channel. The info line's step key names only the
  field, and a step keeps the value of each event it changes, by id, merged into what the record keeps (a JSON merge
  patch): another event selected meanwhile shows its own value, and each dragged event the drag's, also alone after the
  drag changed it with others. Its undo steps still name the selection: `sendStep`'s `merge`, its last parameter, names
  the merge key instead of the step key, here by the selection's size and a hash of its ids, so a wheel gesture that
  goes on over the field while another event is selected is an undo step for each event; a newer step replaces only a
  waiting one of the same merge name, so the last step of each selection reaches the engine. The velocity field of an
  in-place editor's notes does the same by note id (#1550). A relative step goes from each item's value as the field
  would show it, the one kept where the record has one, else the project's, so a wheel turn on a wider selection moves
  the others by one, not by what the project still lacks of the first one's kept value (#1632). A value kept is as old
  as the record unless the project was read since: a step sent while none of the record's is out and a project read
  after its last taken step is in starts what the record keeps afresh, so a value from before an undo doesn't show for
  an event selected after a step on another. A view showing what that update handed on still asks `sending` and `ahead`
  about it, and a later gesture makes the record again. The records go only while some view reads the project, as the
  event display does: a binding without one keeps them all for the session, and a view that asks `ahead` about another
  query's answer than `project.get`'s may find the record gone before that query answers again.
- **Events.** `on(name, handler)` calls `handler` with every event of that name, from whichever client caused it: a
  change made through MCP, Lua or another window reaches the UI the same way as the UI's own. The returned
  `Subscription` ends the handler when it goes, so a view that closes stops listening; subscriptions must not outlive
  the binding. A handler may end its own subscription or others.
- **Shared project reads** (#625, #378, #1880). `ui::ProjectReads` sends the `project.get` of all views that read the
  whole project after a change, such as the event display, the mixers, the editors, the tempo and signature lanes and
  the transport controls: those that ask while the binding hands on the same answer or event share one read, and one
  asked later, while that read is out, gets the next one, sent once it is answered, as what it asked for may have
  changed after the read went out. So does one asked after the binding sent a command that may change the project (any
  but queries and those of `sendState`), such as the tempo field's after its `project.set`: a read that went out before
  the command has the old value. The binding has the one they share (`EngineBinding::projectReads`), so a change costs
  one whole-project read however many views are open. Each view still updates all it shows after the read, which costs
  more than the read: a mixer asks for every strip where it can play and send, so what builds those lists (`routing`,
  `outputChoices`) copies no JSON and runs once a strip. That took most of the 4 s after a click on Write Automation in
  the track list in a project of 64 tracks, in a Release build with a mixer open; now it takes under 1 s.
  `tests/mixerwindow_tests.cpp` has the benchmark ("a track list switch in a project of 64 tracks reports its time") and
  checks that such a switch costs one read, and Mute, which changes only a channel, none.
- **Changes the views take without a read** (#1881). The views read the whole project after every `history.changed`,
  which made each step of a drag cost a `project.get` per view: about ten of them in the project window with a mixer,
  and with them the layout of every view, so a fader drag in a project of 64 tracks fell behind the mouse by 150 ms a
  move in a Release build. `history.changed` names the events of a command's step ([edit-history.md](edit-history.md)),
  and `changedOnly(event, names)` tells whether they are all of those names. After a step that changed only channels,
  `changedOnly(event, {"channel.changed"})`, or only a bus's volume, `changedOnly(event, {"bus.volume.changed"})`, no
  view reads: the mixer and the event display take each channel that `channel.changed` brings into the project they
  read (`takeChannel`, in place, as `project.get` shows channels the same way), and each bus that a `bus.changed` or
  `bus.volume.changed` brings (`takeBus`), and the mixer updates only that channel's or bus's strip. They keep a
  step's events until their `history.changed` (`ChannelSteps`) and drop them for a step that changed more, which they
  read: a `track.add` that
  routes the selected tracks into its new group channel changes their channels too, and taken before the read brought
  the group, they named a channel the project didn't have, which the inspector's output list showed as none and sent
  back. The event display lights the toolbar's mute, solo and listen buttons again and asks again for the targets of
  the tracks and busses with open automation lanes whose channel or bus changed
  (`requestChangedTargets`), whose static value line shows the channel's or bus's value. It counts the channel in `loads()`,
  so the views that show channels from its project, the track list, the inspector and the sampler and drum machine
  panels, show it too,
  but not in `answers()`, which the views that show no channel go by (the info line, the in-place editors, the ruler and
  transpose tracks), and `read()` moves on with it only while no `project.get` is out, since the project still lacks the
  steps that read is for; it lays out the track list again only when more than the channel's levels and sends changed
  (volume, pan, MIDI volume and pan, sends), which the track list doesn't show. The edit history panel reads
  `history.get` after each step quietly (`sendQuietly`) and draws only its own window, so the answer doesn't draw every
  window again. The other views that read the project after each step (markers, tempo and signature tracks, transport,
  track visibility, the MIDI and sample editors) show no channel and skip it, and a step that changed only a bus's
  volume (`bus.volume.changed`) too; so does the inspector's read of the in-place editors. Anything else about a bus —
  its name or its ports — is a `bus.changed`, which those views read for. Two views show what comes from channels: the
  pool counts the clips that sampler tracks and drum pads play, and a drum editor's Show Drum Sounds in Use by
  Instrument lists the pitches that the drum pads play (`editor.get`'s `soundsInUse`). They skip only steps that
  changed nothing but channels' levels and sends or a bus's volume (`LevelSteps`, which keeps each channel as its last
  `channel.changed` or the editor's last project read brought it; one it hasn't seen counts as changed, so the pool
  reads once at the first step of a channel that changed before it opened), and after any other channel-only step,
  such as Reset Pad, the pool reads the pool again and the editor its
  view. A view whose step was answered shows the engine's value then, since no read follows. The records
  of the controls' steps still go only after a project read, so they stay until the next change that isn't only
  channels' or a bus's volume.
- **Waking the UI.** The UI thread sleeps until something happens (docs/architecture.md, "UI shell"). When the
  binding's client queues a result or an event, the engine's thread calls `Shell::wake`, which pushes a wake-up event
  into SDL's event queue; more messages before the next update don't wake it again, so a burst of events can't fill
  SDL's queue. In each step the shell calls `EngineBinding::update` (`Shell::eachStep`), which hands everything that
  arrived to its handlers, in the order the engine sent it.
- **Settling.** `settle` sends the steps that wait and hands on results and events until no command that isn't a query
  is out, including those that the handlers send, e.g. around a user script, so that what it ran through the UI is in
  its undo step ([scripts.md](scripts.md)). A query that what the user does next waits for goes out with
  `sendAwaited`, and settling waits for it too. Meanwhile `afterAwaited` holds what the user does, the event display's
  actions and engine key commands, and runs it in order once the answers are in, after their handlers: Delete right
  after a range is drawn edits the range where `snap.zeroCrossings` moves its edges, an undo after it comes after it,
  a script that draws a range and deletes it has the delete in its step, and a press while they wait waits for them
  before it starts another range ([tools.md](tools.md), #1086): `awaitHeld` hands on results and events until nothing
  is held, for at most two seconds, not for other commands out, and what is still held then runs on the range as it
  is (#1179). Only the event display's actions and engine key commands wait so; the UI commands of other views, such
  as the track list's, run at once ([key-commands.md](key-commands.md)), and so do a user script's own engine calls
  ([scripts.md](scripts.md)). The marker lane's double click asks for its range with `sendAwaited` too.
- **Frame rate.** Views update data models in their handlers; the window draws once in the step, after all of them,
  and drawing waits for vsync. However many events arrive between two frames, the UI lays out and draws once.
- **Drawing what arrived.** The shell draws a window only when something asks for it (docs/architecture.md,
  "UI shell"), and what the engine sends changes documents outside input, which asks for nothing by itself (#715).
  So when results or events reached handlers in an update (a command's `done`, `onResult`'s or `on`'s handlers), the
  binding calls the function the app gave it, which has the shell draw every window in that step
  (`Shell::requestRender`): a handler may change any window, and the binding can't tell which. That costs one frame
  per window for each step in which messages reached handlers, however many did; events that no handler takes and
  results that nothing waits for draw nothing. The UI's Lua `gnubase.on` handlers draw every window the same way
  (`Runtime::dispatchEvents` tells whether one ran). Two kinds of values arrive again and again and draw only what
  they changed, so that windows nothing changed in stay idle: watched values (below), which change once a frame, and
  queries a view repeats, which it sends with `sendQuietly`, e.g. the status line's record time once a second: their
  `done` asks for its own window (`Rml::Context::RequestNextUpdate(0)`) when it changed what an element shows.
- **High-rate values.** Meters and the playback position change faster than the UI draws, and they never become events
  or JSON (docs/architecture.md, "Engine API"). `watch(shows, read, apply)` reads such a value in every update and calls
  `apply` only when it changed: the UI sees the newest value once a frame, and values in between are skipped. `shows` is
  the element that shows the value: after `apply`, its window draws in that step (`Rml::Context::RequestNextUpdate`),
  and no other window does for it. An `apply` that returns `bool` tells whether it changed what an element shows, and
  the window draws only then (#745): the transport controls' time displays follow the position once a frame, but their
  window draws only when a display's text changed, so the time display window that shows only the beat draws twice a
  second at 120 BPM. The markers window uses the same bool result: it follows the position but draws only when its
  locate arrow moves to another marker. While the transport plays, the windows whose displays change draw once a frame
  at most, and the others stay idle. Watches that end a gesture after a pause, the tempo field's wheel turns and Tap
  Tempo's taps, pass the transport controls' root: their `apply` shows the field and the Tap button again, and after a
  single tap no command is sent, so no answer would draw the window (#795). While the binding watches values, the shell
  steps at least once a frame (`ui::g_framePeriod`, 16 ms) even without events, but draws only what changed; without
  watches it sleeps. `Engine::playbackPosition` reads the project cursor without a command and without waiting; the
  meters follow with #111. MCP and Lua get the same values through queries (`transport.get`).
- **Command log.** `engine.commandLog` returns the last 256 commands that ran, oldest first, without queries: each
  with its request id, the client that sent it (`ui`, `mcp`, `lua`, `app` for the command line, `engine` for the
  engine's own commands such as a driver's reset), the command, its parameters, and the error if it failed. An MCP
  client or a Lua test sees there what a click in the UI did; events name the same request id.
- **Checks.** `tests/enginebinding_tests.cpp`: results and events reach the UI thread only in `update`, after the
  binding woke it, once for any number of messages; subscriptions end with their objects, also from inside a handler;
  results reach `onResult` handlers for the UI's own commands only; watched values arrive once an update, only when they
  changed; a gesture's steps go one at a time, the newest replacing those that wait, as one undo step, without holding
  up another control's, and steps without a gesture or of another gesture are kept, also after a refused one; a waiting
  step of one merge name isn't replaced by the next of another, and each name is an undo step (#1556); the record of a
  control's steps goes away in the update after the one that handed on a project read sent after their last answer, not
  one sent before it, nor while another is out, nor a failed one (#1370), also after a refused one, and a later gesture
  makes it again; the record keeps what the control shows, merged step by step, while the control is ahead, and lets it
  go with the record, and a step after a project read newer than its last taken one starts it afresh (#1550); settling
  sends the steps that wait and waits for commands that change things and for queries sent with `sendAwaited`, and for
  what their answers send; what `afterAwaited` holds runs after the answer, in order, what a held one runs itself at
  once, and after another awaited query that a held one sends; `awaitHeld`, as a press calls it, waits for the awaited
  answers only, not for a slow command that isn't a query, and what is still held when it times out stays held.
  `tests/eventediting_tests.cpp` checks that a press gives up on the zero crossings after two seconds and runs the held
  edit on the range as it is, while a command holds the engine until after the press, and that an action of an event
  display that is gone by the time it runs sends nothing. `tests/scripts_ui_tests.cpp` has a user script draw a range
  with Snap to Zero Crossing on and delete it through the UI: the delete is in the script's undo step, and an undo after
  it undoes the delete. `tests/mixerwindow_tests.cpp` and `tests/inspector_tests.cpp` drag faders, knobs and value
  fields (the inspector's and the info line's) and turn the wheel while the engine answers late (`test::LateDrag`,
  `test::lateSteps` in `tests/uiapp.h`): the control never goes back toward an earlier step, and the engine and the
  control agree at the end; while a control moves faster than the engine answers, the other mixers and the inspector
  that show its channel follow its steps. A mixer step and an info line volume step that the engine refuses, its track
  or one of the selected events being gone, show in the command log, leave no undo step and let the control show the
  engine's value again; a strip made again while its fader's step is in flight shows the engine's volume at once, not
  the widget's default. With the engine held behind a drag's last step (`test::CommandHolds`), so that the display shows
  a read from before it: the inspector shows another audio track's own volume in the dragged field, and back on the
  dragged track the drag's value; the info line shows another audio event's own volume, not the dragged event's, and
  back on the dragged event, answered after the last step while the read after it is held, the drag's value; it shows
  another MIDI part's own transpose, and one of two parts dragged together selected alone the drag's value; another note
  of an in-place editor shows its own velocity, and the dragged note the drag's (#1550). `tests/sampler_ui_tests.cpp`
  and `tests/drummachine_ui_tests.cpp` turn a parameter with the engine held behind the step: another track shows its
  own value, and the turned track the turn's. One test changes the transport through MCP and checks a document shows it,
  then clicks the document's button and finds the command in `engine.commandLog`, sent by `ui`. Two more check drawing
  without input: a watched value draws its own window in the step it changed in, and no other window; events from MCP,
  results (a command's `done` or an `onResult` handler) and posted work draw every window once in the step they reach
  handlers, events or results that nothing takes draw nothing, and a quiet query draws only the window its `done` asks
  for. An `apply` that says it changed nothing draws nothing. `tests/transportbar_tests.cpp` plays the transport in the
  app's UI with no input and checks that the project cursor, the transport bar's and the time display window's time
  displays are drawn in every step they change in, also for a position set through Lua, that a mixer window doesn't draw
  at all, idle or during playback, and that the time display window showing only the beat draws in the steps the beat
  changes in and in no other. `tests/tempotrack_ui_tests.cpp` taps Tap Tempo once and checks that the tap ends after the
  pause with no input, in a step in which the transport bar's window draws. `tests/markers_ui_tests.cpp` plays across
  markers with no input: the markers window draws in the steps its arrow moves in and in no other.
  `tests/statusline_tests.cpp` checks that the project window draws the record time in the step its text changes in.
  `tests/scripting_tests.cpp` checks that `dispatchEvents` tells whether a Lua handler ran, and
  `tests/uiscripts_tests.cpp` that a document's `gnubase.on` handler draws its window in the step its event arrives in,
  for an event that no C++ view takes. `tests/engine_tests.cpp` checks the command log and the clients' wake-up,
  `tests/shell_tests.cpp` the step tasks, the frame rate, and that posted work and file dialog answers, the OS's and
  automation's, draw.

The transport playback test also opens the transport panel, whose time displays are `<textdisplay>`s, and checks that
its window draws in every step its primary display changes in, without input. The marker window tests also close its
native window while playing: its playback watch ends, later edits send no project reads for it, and reopening it lists
the current markers.

Each value step first sends older steps waiting under other keys, including the last waiting step of another view's gesture. This also holds when returning to a view whose earlier step is still in flight. Switching from a mixer fader to the inspector therefore leaves the engine at the inspector's newer value, with the completed drag before it in undo history. A control's ongoing drag still coalesces its own pending steps.

Answered step records already go away after a successful project read newer than their last answer and a following update, once no read is outstanding. This also bounds the keys from repeatedly opened views; no record with a waiting command or answer is erased. Tests cover repeated view owners, ordering and undo across views with the engine held, and panners following another mixer's drag.
