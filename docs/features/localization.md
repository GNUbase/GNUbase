The localization foundation (#52, M04) lives in `src/ui/stringtable.h`. It is UI code: the headless engine keeps its
command names, schemas and data independent of the language in which the UI presents them. The table supports English
lookup, translations, named arguments, plural selection and pseudo-localized lookup. The UI loads it at startup and
exposes it to RML, Lua and C++; the script console, the tempo, signature and bar dialogs, the project file and pool
dialogs, the track and bus dialogs, the export and render dialogs, the mixer dialogs, the recording and click dialogs,
the project and event color setup dialogs, the start screen, the transport controls and time display, the Windows
dialog, the preferences and key commands dialogs, the mixer's strips, snapshot controls and channel settings window, the
Audio Connections dialog, the track controls settings dialog, the track list, the inspector, the info line, the list
editor, the sample and audio part editors, the controller lanes, the chord pads, the sampler and drum machine panels,
the pattern editor, the history panel, the pool panel, the meter display and the project window's File, Edit, Media,
Project, Audio and MIDI menus, menu bar, toolbar and layout menus are migrated, as are the MIDI editors' toolbar, their
part editing menus, their chord editing section and Visibility tab, the in-place editor's multiple part controls, the
panels' and strips' titles, the windows' native titles, the undo step names the UI gives its transactions, the Track
Versions pop-up menu, the Tap Tempo message, the titles and filter names of the file and folder dialogs that the OS
shows, the time signature lane's click pattern questions, the color menu's reset item, the notices after a save that
left media files out and after an export that left tracks or files out, the safe start mode's questions, the exported
key command assignments document, the ADM authoring window and the format converter's panel. The Modulators tab,
whose modulator types, parameters and choices are the engine's text and still need the audit's user-data marks,
the messages that the project files show around a failure, and how engine errors are presented, follow in later
slices of #52.

- **Catalog.** `resources/strings/en.json` is the English string table, containing common actions, script-console
  messages, a counted track selection message and the text of the migrated dialogs. It is a nonempty JSON object with
  stable ids such as `common.save`. A value is either a string or an object with exactly two string members, `one` and
  `other`. `ui::StringTable` reads and validates the whole catalog at
  construction. Missing files, malformed JSON, duplicate keys, empty ids and invalid entries are errors that name the
  catalog; entry validation also names the message id.
- **Translations** (#172). A translation is a catalog of its own next to the English one, named after the language, such
  as `resources/strings/de.json`, with some or all of the English ids. Its message `language.name` is what the language
  calls itself. The user setting `ui.language` (`en` by default), Language on the General page of the preferences
  (reference manual p. 1608), names it. As in the reference, a change takes effect the next time GNUbase starts:
  `app::AppUi::chooseLanguage` puts the translation's messages in place of the English ones (`StringTable::translate`)
  before any text shows. What a translation lacks stays English, and so does an entry that doesn't fit, one with other
  arguments than the English message, for example, with a warning in the log. A language without a file is English.
  Pseudo mode changes the translated messages. Engine errors, command descriptions and the undo steps the engine names
  itself (from a command's name) are English in every language; the undo steps the UI names come from the table
  (`undo.*`). There is a German translation of the menus, the toolbar, the
  transport, the start screen, the project files' questions, Add Track, the workspaces and the settings window.
- **Translating.** Contributors need no build, only an installed GNUbase and Python:
  1. `python tools/translations.py fr` makes `resources/strings/fr.json`, or brings an existing one up to date: it puts
     the messages in the English order, removes those that English no longer has, and prints the ones not translated
     yet as JSON.
  2. Translate printed messages and paste them into the file, `language.name` first. Any part is useful: the rest stays
     English. Keep the names in braces, such as `{name}`, as they are, but put them where the language needs them, and
     keep the dots at the end of menu items that open a dialog. A message that is the same in both languages goes in
     too, so that it counts as translated. Texts are plain text, not markup.
  3. Run the tool again, which sorts the new messages in.
  4. Try it: put the file into the `resources/strings` folder of GNUbase, choose the language in the preferences and
     start GNUbase again. `--pseudo-localize` shows without a translation where longer texts don't fit.
  5. Open a pull request with the file. `tests/stringtable_tests.cpp` checks every shipped translation: valid messages
     with the English arguments, in the English order.

  When a change adds English messages, translations catch up later; one that removes messages or changes their
  arguments runs the tool for each language, or the test says which entries don't fit any more. A message whose meaning changes gets a
  new id, so that no old translation says something else. Plural messages have the forms `one` (exactly 1) and `other`,
  as English and German do. A language that needs other forms or another rule, such as French, whose `one` counts 0 too,
  or Polish with its `few`, needs them in `StringTable::plural` first. A script that the fonts lack needs a font
  ([fonts.md](fonts.md)).
- **Lookup.** `strings.text("common.save")` returns plain UTF-8 text. Callers must encode it when inserting it into
  RML, as they must with any user text; the table contains text, never markup. An unknown id returns that id unchanged,
  including in pseudo mode, and logs one warning per id for the lifetime of the table, shared between plain and plural
  lookup. An unknown id does not throw out of an event handler. `contains` checks existence without logging; tests
  catch missing ids. Using `text` for a plural entry, or `plural` for a plain entry, still throws
  `std::invalid_argument`. The table reads a file at construction and allocates during lookup, so it belongs on the UI
  thread, never an audio thread.
- **Arguments.** Templates use named arguments, for example `Open {name}?`, supplied with
  `strings.text(id, {{"name", projectName}})`. Names start with an ASCII letter or underscore, followed by ASCII
  letters, digits or underscores. Arguments may repeat or change order. Missing and unused arguments are errors.
  Substitution takes one pass: braces, non-ASCII characters and markup characters in an argument remain literal text.
  Braces in templates delimit arguments; a literal brace can be supplied as an argument value. Unmatched braces,
  nesting and empty argument names are invalid. Both plural forms must use the same set of argument names.
- **Plurals.** `strings.plural("selection.tracks", count)` chooses `one` only for a count of one, otherwise `other`,
  including zero. Counts are unsigned 64-bit integers. `{count}` is supplied automatically if the template uses it;
  passing an argument named `count` to `plural` is an error. Further named arguments work as in `text`. Each form is
  a whole message, so callers do not build a plural by concatenating a number, a noun and a suffix.
- **Pseudo-localization.** `strings.setPseudoLocalized(true)` makes subsequent lookups use the existing
  `ui::pseudoLocalize` transform ([fonts.md](fonts.md)): accented letters, brackets and extra length. The transform
  runs on the chosen template before argument substitution, preserving project names, paths and other user data.
  Disabling it restores English lookup without rereading the file. Start the windowed app with `--pseudo-localize`
  to select pseudo mode before any documents load; the default is English. This does not change headless engine data
  or persist a preference. Existing views are not refreshed when the table's mode changes. Hard-coded UI text remains
  untransformed so that it can be found as surfaces migrate.
- **RML.** `ui::registerLocalization` (`src/ui/localization.h`) installs a plugin that translates documents before their
  `onload` handlers, including documents loaded again by live reload. `data-i18n="console.reload"` supplies an element's
  plain text, `data-i18n-title="console.reloadTip"` its tooltip, and the body's
  `data-i18n-document-title="console.title"` its document title. Text is inserted as a text node, so a catalog value
  cannot inject markup or data-binding expressions. `data-i18n-label="transport.section.locators"` supplies the `label`
  attribute that docking reads for a section. `data-i18n-help="help.menuBar"` supplies the `help` attribute that the
  [context help](context-help.md) panel reads, also on a document's `<body>`. These attributes use plain messages
  without arguments; dynamic messages use Lua or C++ lookup. Elements whose contents are replaced should be leaves. RML
  that C++ inserts after its document loaded is translated with `ui::localize(element, strings)` (`localization.h`),
  which the plugin itself uses for a document.
- **Lua and C++.** `gnubase.ui.translate{id="common.save"}` returns a string; its optional `arguments` table supplies
  named strings. Supplying a nonnegative integer `count` selects plural lookup, for example
  `gnubase.ui.translate{id="selection.tracks", count=2}`. Dynamic RML must escape the returned text as any other text.
  C++ uses the app's table directly, including for native window titles; UI classes that write a dialog's text, such
  as `ui::ProjectFiles` and `ui::PoolPanel`, take the table in their constructor. `ui::localizedRml` (`localization.h`)
  turns a message whose arguments are user data, such as a file or template name, into RML: the message encoded and
  each argument in a span marked `data-i18n-user`. The table outlives RmlUi's plugin and the Lua callbacks that
  reference it. Select the language at startup; runtime language switching and view refresh are not
  implemented in this slice.
- **First migrated surface.** The script console's window and document titles, its menu label, toolbar labels and
  tooltips, Lua-created Run/Edit buttons and empty-list messages use the table. Script names, code, output and runtime
  diagnostics stay as supplied. `data-i18n-user` marks these user-data subtrees for the pseudo audit.
- **Insert rack.** The Inserts rack shared by the inspector, the mixer strips and the channel settings window
  (`ui::InsertRack`, [plugin-slots.md](plugin-slots.md)) takes its labels, tooltips, menu items and selector text from
  the `inserts.*` table entries; plugin, parameter, destination, preset and track names stay user data, marked
  `data-i18n-user` where the audit reads them. Its selector, Preset Management pop-up, preset menu and save dialog, slot
  context menu and rack are audited in pseudo mode by `tests/inserts_ui_tests.cpp`.
- **Mixer Read/Write Automation tooltips.** The R and W buttons on a track's mixer strip take their tooltips from
  `automation.read` and `automation.write`; the rest of the mixer's C++ text stays as before.
- **Tempo, signature, bar and project file dialogs.** Insert Tempo Event at Cursor, Process Tempo, Calculate Tempo from
  MIDI Events, Set Definition from Tempo, Insert Time Signature Event, Process Bars, Back up Project Options and its
  progress, Prepare Archive, Clean Up Media Folders, Save as Template (also as Rename Template and Rename Project),
  Delete Template (also as Delete Project), Rename Version, Replace File, Remove Tracks, the Lua confirmation, Unsaved
  Changes and Revert's question about new files take their titles, labels, buttons and drop-down options from the table
  (`tempo.*`, `signature.*`, `bars.*`, `note.*`, `backup.*`, `files.*`, `pool.*`, `tracks.*`, `versions.*` and
  `common.*`). Their Lua messages for text that isn't a tempo or a signature, the start screen's rename and delete
  titles and messages, Save As's replace question and the pool's counted questions come from it in Lua and C++. File
  names, template names, the backup's current file and the files Clean Up lists are user data. The confirmation's caller
  still supplies its own title, message and OK text; those migrate with the caller's document. Engine errors shown in
  these dialogs stay as the engine words them. Other menus, windows, dialogs and engine error presentation still need
  migration, so the ticket's acceptance criterion, a pseudo-localized UI without hard-coded text, remains open.
- **Quick controls.** The mixer Quick Controls section header and its Show Quick Controls as menu and assignment
  tooltip, and the rack's global (VST) quick control buttons, settings menu, focus tooltips and empty-slot label take
  their text from the table (`quickControls.*`); the instrument panel's parameter quick control menu takes its items
  from the inserts entries (`inserts.*`). Parameter names and values come from the engine and stay as supplied: the
  name span and value control are marked `data-i18n-user`, not the whole row. `tests/mixerwindow_tests.cpp` and
  `tests/instrumentrack_ui_tests.cpp` audit the new surfaces in pseudo mode.
- **Track and bus dialogs.** Add Track on all its pages, Add Input/Output Bus (also Add Child Bus), Add Rack
  Instrument, Track Preset (Save, Load and Add), Import Options for tracks, Split Multi-Channel to Mono, Merge Mono to
  Multi-Channel, Freeze Channel Options and Unfreeze Channel Options take their titles, labels, buttons, tooltips,
  options and Lua messages from the table (`addTrack.*`, `bus.*`, `rack.*`, `preset.*`, `import.*`, `split.*`,
  `merge.*`, `convert.*`, `freeze.*`, `unfreeze.*`, `format.*`, `trackType.*` and `common.*`). Options whose text Lua
  builds from engine data, such as the add-track routing lists, the preset lists, the rack instrument list and the
  import destination lists, keep track, bus, preset, instrument and processor names as user data by marking those
  `option` elements `data-i18n-user`, which `ui::Automation::dom` reports as `userData` on the option so the pseudo
  audit skips only them and still checks the fixed entries beside them, such as 'No Bus' and 'New Track'. The Track
  Preset missing-media message and the Import Options project settings put user data, such as file names and preset
  names, in `data-i18n-user` spans. Engine errors shown in these dialogs stay as the engine words them.
- **Export and render dialogs.** Export Audio Mixdown and its format options, presets, recent paths and export queue,
  Render Settings under both of its titles, Render Tracks and Render Selection, and Rendering Audio take their titles,
  labels, buttons, tooltips, options and Lua messages from the table (`mixdown.*`, `render.*`, `bitDepth.*` and
  `common.*`). `mixdown.queueDetails` carries the queue entry details, with its values translated, the folder in a
  `data-i18n-user` span and the entry name in another; user entries in the preset and recent-path lists are marked
  `data-i18n-user` option by option, so fixed entries such as 'Custom Settings' and 'Recent Paths' stay audited.
  `ui::TrackList` takes the table for the selection title, and `ui::ProjectFiles` uses it for the progress dialog's
  estimated time and Close Gaps text. The engine's job detail and error words stay as the engine words them, and engine
  detail in the progress dialog is marked `data-i18n-user`.
- **Mixer dialogs.** Link Group Settings, VCA Fader Automation, Mixer Snapshot Recall Settings, the Mixer Snapshot
  Recall warning and Channel Latency Overview take their titles, labels, buttons, tooltips and drop-down options from
  the table (`linkGroup.*`, `snapshot.*`, `latency.*`, `common.*`). The Select VCA Fader list keeps the VCA faders'
  names as user data by marking those `option` elements `data-i18n-user`, so the fixed 'New VCA Fader' entry stays
  audited; Channel Latency Overview puts its channel's name in a `data-i18n-user` span in its title and each source's
  name in a `data-i18n-user` cell, while its types and Total Channel Latency come from the table. The snapshot warning
  and recall settings dialogs are static documents translated by the localization plugin. Engine data such as channel
  and plugin names stays as supplied.
- **Mixer window and project window dialogs.** The mixer window's title, menu bar and four menus take their text
  from the table (`mixer.title` and `menu.*`). The floating panel window's Dock button and Automation Functions menu
  (`panelWindow.*`, `automationPanel.*`), Project Setup (`projectSetup.*`) and Studio Setup (`studioSetup.*`) take
  their titles, labels, buttons, tooltips, options, validation messages and status text from the table. Project
  Setup's frame rates, time formats, file types, pan laws and volume choices and Studio Setup's built-in choices,
  units, MIDI Activity descriptions and validation messages come from it in Lua; Studio Setup marks user device and
  port names, MIDI input names and a failed-device message as `data-i18n-user`. `tests/localizeddialogs_ui_tests.cpp`
  audits the mixer window with its menus, a floating panel window, Project Setup with a validation message, and every
  Studio Setup page with a validation message in pseudo mode.
- **Workspace and zoom preset dialogs.** New Workspace, the Workspaces organizer, Save Preset and Organize Presets take
  their titles, labels, headings and buttons from the table (`addWorkspace.*`, `workspaces.*`, `zoomPreset.*`,
  `zoomPresets.*` and `common.*`). Workspace names in the organizer's lists are user data marked `data-i18n-user`, and
  an engine error in New Workspace shows in a `data-i18n-user` element. The preset rows that the event display and the
  controller lanes build in C++, each with a Delete button, take its text from the table too; `ui::EventDisplay`,
  `ui::ControllerLanes`, `ui::KeyEditor`, `ui::MidiEditor` and `ui::InPlaceEditors` take the table in their
  constructors. `tests/localizeddialogs_ui_tests.cpp` audits the four documents and both sets of preset rows in pseudo
  mode.
- **Rule editor and input transformers.** The rule editor, the project input transformer, a track's input transformer
  and the project rule editor take their titles, labels, buttons and drop-down choices from the table (`ruleEditor.*`
  and `common.*`), including the bracketed filter lines, filter and action tables, note-event types, scales, project
  media types, container types, properties, operations, switches and time domains. The counted events-found message is a
  plural entry, and validation messages name the filter or action line and parameter through named arguments. Preset
  names are user data (`data-i18n-user`), as are the empty preset and bracket choices, which have no text, and an engine
  error; what the dialog writes itself is translated. `tests/ruleeditor_ui_tests.cpp` opens the rule editor, both input
  transformers and the project rule editor in pseudo mode, auditing their titles, labels, tables, messages and a saved
  preset.
- **Recording and click dialogs.** Lock Record, Max. Record Time, the Click Pattern Editor and Metronome Setup take
  their titles, labels, buttons, tooltips, options, descriptions and Lua and C++ messages from the table
  (`lockRecord.*`, `maxRecordTime.*`, `clickPattern.*`, `metronomeSetup.*` and `common.*`). The Lock Record question and
  confirm button follow what was refused; Max. Record Time's window title and the remaining time `ui::StatusLine` writes
  (its outer message and hour/minute or minute/second formats) take their numbers as named arguments.
  `ui::ClickPatternEditor` takes the table for its heading, grid labels, tooltips, list and stored message, keeping
  pattern names as user data by marking their options `data-i18n-user` and the stored message's name in a
  `data-i18n-user` span with `ui::localizedRml`. Metronome Setup marks output bus names in `data-i18n-user` spans and
  MIDI ports, instrument tracks, preset names and an unavailable destination as `data-i18n-user` options, and translates
  its grid, preset lists and validation messages in `resources/ui/metronome-patterns.lua`. Engine errors stay as the
  engine words them.
- **Start screen.** The Projects window takes its titles, column headings, buttons, Sorting Options, template category
  filter, audio and location fields and context menus from the table (`start.*`, `files.category*` and `common.*`).
  `ui::ProjectFiles` writes the columns, so they use the table directly; the Show in File Explorer item has its own
  text per platform (`start.revealWindows`, `start.revealMac`, `start.revealLinux`). The rows of the lists, a user
  location's heading, and the audio driver and stereo output options are user data (`data-i18n-user`).
- **Transport and time display.** `resources/ui/transport.rml`, the fragment `app::AppUi` fills into the transport bar
  and the transport panel, and `time-display.rml` take their section labels and tooltips, button texts, setup pane
  buttons and the Tap Tempo and time format menus from the table (`transport.*`, `timeFormat.*`, `timeDisplay.*` and
  `setup.*`); the two windows' native titles come from `transport.window` and `timeDisplay.window`, and the Tap Tempo
  message `ui::tapTempoMessage` comes from `transport.tapTempoMessage`, with where the tapped tempo goes in
  `transport.tapTempo*`.
- **Project window.** The menu bar's buttons, the toolbar's section labels, tooltips and button texts, the track list
  header, the status line's tooltips, the Workspaces, Window and window layout menus and the setup panes take their text
  from the table (`menu.*`, `toolbar.*`, `workspaces.*`, `windowMenu.*`, `windowLayout.*`, `statusLine.*` and
  `setup.*`). The File, Edit, Media, Project, Audio, MIDI, Transport, Studio and Help menus take their item labels
  from the table too, as do the track list's context menu, the event display's context menu and the toolbar's pop-up
  menus for Automation Mode, Snap Type, Grid Type, object sizing, line, play and time warp modes, nudge and auto-scroll
  (`menu.*`,
  `automationMode.*`, `snapType.*`, `gridType.*`, `objectSelection.*`, `lineMode.*`, `playMode.*`, `warpMode.*`,
  `autoScroll.*`, `preferences.*` and `toolbar.*`); an item that holds a submenu carries its label in an inner span with
  `data-i18n`, since `data-i18n` replaces the item's children. `ui::EventDisplay` builds the grid type menu and shows
  the chosen grid type in the toolbar button through `gridType.*`. The Automation Functions menu that the project
  document holds takes its items from `automationPanel.*`. The Track Visibility Configurations button, menu and panel,
  and the configuration name dialog, take their text from `trackVisibility.*` and `common.*`, keeping configuration
  names as user data in `data-i18n-user` spans and menu items, and the name-taken message takes the name as a named
  argument. Macro names, script names and the track versions' names and IDs stay user data, marked `data-i18n-user`;
  `app::AppUi` writes the fixed Key Commands and Script Console items from the table. `ui::StatusLine` writes the record
  format with named arguments and `ui::WorkspacesMenu` takes the table for No Workspace and the G and P type badges,
  keeping workspace names as user data in a span of their own. The Audio Device Lost and Audio Device Silent messages
  come from the table with the device name as a `data-i18n-user` argument (`ui::localizedRml`). The zoom presets, ruler
  format and nudge settings menus take their fixed items from it too (`zoomPresets.*`, `timeFormat.*` and `nudge.*`);
  the project window's document title is `project.window`. The Track Versions pop-up menu at a track's name takes its
  fixed items from the table as the Project menu's do (`menu.project.*` and `versions.showVersionName`), with the
  versions' names and IDs as user data, as do the panels' and strips' titles: `ui::Panel` and `ui::Strip` carry the
  string-table id of their title, which `ui::Docking` looks up for the tab, the zone's tab menu item and the window's
  title (`panel.*` and `windowLayout.*`).
- **Preferences and key commands.** The preferences dialog takes its title, page names, labels, choices, units, tool
  modifiers and their question, MIDI filter, meter appearance labels, preset controls, messages and preset list from the
  table (`preferences.*`, `common.*`); theme and preset names and meter scale names are user data, marked option by
  option or in a `data-i18n-user` span, so fixed entries such as No Preset stay audited. The key commands dialog takes
  its labels, filter options, preset list, macro names and commands, messages and Remove and Defaults questions from the
  table (`keyCommands.*`, `common.*`); command names, descriptions, key names, macro names and engine errors stay as
  supplied, marked `data-i18n-user`, and messages with user data around them keep their user values in `data-i18n-user`
  spans. The color picker's H, S, V, R, G and B labels come from the table too (`colorPicker.*`), so the picker in
  preferences and other dialogs follows the language. `tests/localizeddialogs_ui_tests.cpp` audits every preferences
  page, its tool modifiers question and messages, the key commands dialog with selected commands, assigned keys, Press
  Key, Remove and Defaults questions and macros in pseudo mode, and checks the channel settings window's title. The key
  command assignments document that File > Export > Key Command Assignments writes takes its title, its heading and its
  column heads from the table (`keyCommands.assignments*`), while the categories, command names and keys it lists are
  the engine's and the platform's; when the file can't be written, the notice's title names the export and its message
  is the error that the write gave (`tests/keycommandsdialog_tests.cpp`).
- **Mixer strips, snapshots and channel settings window.** The mixer's toolbar, channel type filter, visibility agents
  and their menus, zoom palette, level and link controls, the strips' sections (Routing, Pre, Inserts, Equalizer, Strip,
  Surround Pan, Ambisonics Decoder, Sends, Cue Sends, Direct Routing and Channel Latency), their controls, tooltips,
  labels and drop-down choices, the strip and fader-section menus, the link, send and panner menus, and the Device Panel
  title take their text from the table (`mixer.*`, `channelSettings.*`, `channelStrip.*`, `automation.*`, `toolbar.*`
  and `format.*`). Track, bus, plugin, channel, group, snapshot and parameter names and the surround and Ambisonics
  parameters' engine names stay user data: mixed lists mark only the name options `data-i18n-user`, so fixed entries
  such as 'No Bus', 'No Destination', 'Not Connected', 'None', 'No Parameter' and 'Add Effect Track to Send' stay
  audited. The channel settings window's toolbar, sections, menus and document title (`channelSettings.title`) use the
  same entries; its Functions menu takes `mixer.copyChannelSettings`, `mixer.pasteChannelSettings` and `mixer.follow`,
  and its Go to Output button keeps the output's name in a `data-i18n-user` span. The mixer's snapshot buttons, Snapshot
  Functions menu, Snapshots tab and recalled message use `snapshot.*`, with the snapshot name as an argument or in a
  `data-i18n-user` span; the mixer's Visibility, Zones and History tabs use `mixer.*`, with channel names, step names
  and times as user data. `channelstrip::choices` has an overload with the table for the mixer's choices, and
  `ui::EqDisplay` takes the table for its kilohertz tick labels (`eqDisplay.kilo`). The channel latency readout and its
  samples tooltip take their numbers as named arguments (`mixer.milliseconds`, `mixer.sampleCount`), the fader's silence
  shows `mixer.silence`, and the frequency value fields take `mixer.unitHz`. `tests/mixerwindow_tests.cpp` audits the
  mixer window's toolbar, audio, MIDI, VCA and bus strips with every section shown, its menus and pop-up menus, and the
  Visibility, Zones, History and Snapshots tabs in pseudo mode; `tests/channelsettings_tests.cpp` audits the channel
  settings window, its layout pane and Functions menu in pseudo mode. The drum sound Output choices
  (`ui::soundOutputChoices`) stay as they are for the later slices of their surfaces.
- **Inspector.** The inspector (`resources/ui/project.rml`'s panel, which `src/ui/inspector.cpp` builds) takes its
  sections' labels and headers, the rows' labels, the tooltips, the buttons' letters and its menus from the table
  (`inspector.section.*` and `inspector.*`); the Basics switches keep the track list's control tooltips and letters
  (`trackControls.control.*` and `trackControls.*Short`), and the channel strip's Pre, Equalizer and Strip sections
  reuse the mixer's entries, with a band's own titles naming its number (`inspector.eqBandOn` and the siblings).
  Messages with a number, such as a quick control's slot, a layer's channel or an equalizer band, come from the table
  with the number as an argument. A value field's readout is a number with its unit: the channel strip's take their
  units from the table (`preferences.unitDb`, `mixer.unitHz` and `preferences.unitMs`), as the mixer's do, so that their
  tooltips are audited, while the fields that have no tooltip (the volume, the delay and the sends' levels) are user
  data (`data-i18n-user`), as are a panner view's speaker buttons, which name the speakers of the destination's
  format. The choices a section's drop-down lists offer come from the table too, with
  buses', channels', devices', patches', articulation maps', effects' and color set entries' names marked as user data
  option by option, so that the fixed entries such as 'No Bus', 'Not Connected', 'No Map', 'No Parameter' and 'Track
  Output' stay audited; the inspector's calls to `channelstrip::choices`, `outputChoices`, `inputChoices` and
  `addSideChainChoices` take the table. The arranger modes and the jump mode's choices reuse the arranger editor's
  entries, and the panning and layer steps are named `undo.panInSurround` and `undo.changeLayerFilter`.
  The lists the inspector builds again as the project changes — the arranger's events and chain, the signature
  events, the layers, and the quick controls' Presets and targets menus — take their text from the table in C++ when
  they are built, since they come after the document's own localize pass; their rows mark only the names the user or
  the engine gives (an event's name, a layer's track name) as user data, so that their buttons' tooltips are audited.
  `tests/inspector_tests.cpp` audits the sections of a track of every kind in pseudo mode, with every section shown
  and expanded and with the send, expression, retrospective and quick controls menus open, and checks those rebuilt
  lists' tooltips and menu items for text from the table.
- **Track controls settings.** The Track Controls Settings dialog takes its title, track types, labels, buttons,
  drop-down entries, preset names list and Lua-built control names and group numbers from the table (`trackControls.*`,
  `addTrack.type*` and `common.*`), and the control tooltips and shortcut letters of the track list and the dialog's
  preview come from the same `trackControls.control.*` and `trackControls.*Short` entries. Preset names in the preset
  drop-down stay user data, marked option by option; the preview's controls, including the tempo type's choices, are
  translated in C++. `tests/tracklist_tests.cpp` audits the dialog with a preset and every track type's controls in
  pseudo mode.
- **Markers window, Statistics and small dialogs.** The Markers window takes its toolbar labels, tooltips, menu items,
  column headers and marker types from the table (`markers.*`), and its marker track drop-down marks track names as
  user data. Statistics takes its title, Close button and all table labels, units, channel names and note names from
  the table (`statistics.*`), with each clip's name as user data; `analysis-job.lua` takes its progress and cancelled
  text from it too (`analysis.*`). The project error dialog takes its title and OK button from the table
  (`projectError.*`), its message is a `data-i18n-user` element, and a notice's title is a string id the caller passes
  (`notices.*`). Auto Fades takes its titles, labels, curve and mode options and length message from the table
  (`autoFades.*`), keeping a track's name in a `data-i18n-user` span and an engine failure in another. Repeat Events
  and Import MIDI File take their titles, labels, question and buttons from the table (`repeatEvents.*`,
  `importMidi.*`), as do the AAF and OMF import and export options dialogs and the question before the import (`aaf.*`,
  `omf.*`, `exchange.*`) and the controller lane preset and quick control preset name dialogs (`preset.saveDialogTitle`,
  `preset.renameDialogTitle`). `tests/localizeddialogs_ui_tests.cpp` audits the Markers window with its menus, the
  Statistics window's tables, Auto Fades for the project and a track with its length message, the project error
  dialog, the AAF and OMF export and import options dialogs with the question before the import, Repeat Events, Import MIDI
  File and both preset name dialogs in pseudo mode.
- **The OS's file and folder dialogs.** The titles and the filter names of the dialogs that the OS shows come from
  the table too (`fileDialog.*`), both in `app::AppUi` (`src/app/appui.cpp`, `appexchange.cpp`, `appmidifunctions.cpp`
  and `appscripts.cpp`) and in `ui::ProjectFiles`: Open Project, Save Project As, Back up Project, Select Project
  Folder, Save and Load Selected Channels, the imports and exports of MIDI files, of audio files and of the audio of
  video files, of tracks and track archives, of exchange files, articulation maps, SysEx, remote and MIDI device
  setups, key commands and their assignments, drum maps, pattern presets, input assignments, a track's picture, the
  controller script that Add MIDI Controller Surface imports, the File Path of the render dialogs and the folders that
  the export dialogs ask for, with the All files, Audio files, MIDI files, Wave files, Video files, DAWproject files
  and other entries beside them. A title that names an exchange format builds its own message,
  `fileDialog.importExchangeFile`, with the format's name as an argument; the tempo track's and the markers' titles
  are `fileDialog.exportKind` and `fileDialog.importKind` with the type as an argument, and only their filters have a
  message of their own (`fileDialog.tempoTrackFiles`, `fileDialog.markerFiles`). `AppUi::fileFilter` and
  `AppUi::allFilesFilter` look a filter's name up where the dialog is built. File names, folders, the extension
  patterns and the OS's own buttons stay as they are.
- **Resolve Missing Files.** The dialog takes its title, buttons, messages and the titles of the OS's file and folder
  dialogs from the table (`missingFiles.*`, `common.stop` and `common.close`); file names and paths are user data marked
  `data-i18n-user`. `tests/missingfiles_ui_tests.cpp` audits the dialog in pseudo mode with a missing file.
- **Plugins that weren't loaded.** The notice after a project opened and the tooltips of the slots and instruments it is
  about ([plugin-slots.md](plugin-slots.md)) come from `plugin.notLoaded.*` and `notices.pluginsNotLoaded`; the plugins'
  and tracks' names and an engine error are arguments. `tests/pluginproblems_ui_tests.cpp` checks them in pseudo mode.
- **The text the UI builds in C++.** The surfaces whose text C++ wrote as English literals take it from the table too.
  This slice searched the UI's undo step names (`undo.*` lookups and `history.transaction` descriptions) and the texts
  below; where text stays a literal, the entry says which surface it is.
  - The time signature lane ([signature-track.md](signature-track.md)) asks its click pattern questions with
    `clickPattern.selectSignature`, `clickPattern.copyFirst` and `clickPattern.copiedFor`, the last with the signature
    as an argument, and the plus sign that Show Click Patterns adds carries `clickPattern.title` as its tooltip: the
    row's markup has the id and `ui::localize` translates it once it is in place, since the row rebuilds it as the
    project changes.
  - The color menu's reset item ([colors.md](colors.md)) is `colorMenu.setEventToTrack` or
    `colorMenu.setTrackToDefault`, depending on whether it takes the color from the selected events or resets the
    tracks', so both constructors of `ui::ColorMenu` take the table.
  - The notices after a save or an export ([project-files.md](project-files.md), [track-presets.md](track-presets.md)).
    `ui::missingMedia` builds the message for the media and freeze files that the file refers to where they were,
    `notices.missingMediaFiles`, with the files in a `data-i18n-user` span; a save shows it as the message of
    `notices.missingMedia`. An export shows `notices.exportTracksLeftOut` for the tracks it left out, and then that
    files message, in the notice titled `notices.exportTracks`: a plural entry with a form for a single track and one
    for several, whose names are a `data-i18n-user` span. `ProjectFiles::showNotice` shows RML when its caller passes
    it, and encoded plain text otherwise. `tests/projectfiles_tests.cpp` audits both in pseudo mode, the export's with
    a missing media file and one, then two, tracks left out.
  - The safe start mode's questions (#163, reference manual pp. 1584-1586) are `safeMode.*`: its title, both questions
    and their buttons. The mode comes before the engine and the UI, so `windowed.cpp` reads the table where it found
    the resources and passes `app::safeModeTexts`' texts to the OS's message boxes; without resources, or with a
    catalog that can't be read, they stay English, which `SafeModeTexts` holds. The language preference isn't read
    yet then, so the questions are English in every language.
- **Windows dialog.** Window > Windows takes its title, buttons and drop-down options from the table
  (`windowsDialog.*`); the windows' names come from their documents' titles and are listed as user data. The project
  window, the transport panel and the time display give their documents a translated title
  (`data-i18n-document-title`), so the rows show them translated; `tests/localizeddialogs_ui_tests.cpp` checks the
  rows of the project window and the script console and the titles of the transport panel and the time display.
- **Articulation map setup.** The Articulation Map Setup takes its title, labels, headings, buttons, drop-down options
  and generated default group, articulation and slot names from the table (`articulationMaps.*` and `common.*`), as do
  its Lua-built row labels, add-on badge and modifier note, and the P mark of maps the project uses. Map, group,
  articulation, slot and output names stay user data, marked `data-i18n-user` on the map list, the group options and the
  articulation combinations; an engine error shows in a `data-i18n-user` span. Import Map and Export Map take the title
  and the filter name of the OS's dialog from the table too (`fileDialog.importArticulationMap`,
  `fileDialog.exportArticulationMap` and `fileDialog.articulationMaps`). `tests/articulationmaps_ui_tests.cpp` audits
  the setup with a map, both sound slots, the add-on slot's message and user data in pseudo mode.
- **Editor dialogs.** The crossfade editor, the arranger editor, the offline processing window, the Drum Map Setup and
  the MIDI SysEx Editor take their titles, labels, buttons, tooltips and options from the table (`crossfadeEditor.*`,
  `arrangerEditor.*`, `offlineProcessing.*`, `drumMaps.*`, `sysexEditor.*` and `common.*`). The crossfade editor's
  Lua-built fields, curve type tooltips, validation messages and preset list translate their fixed text while preset
  names stay user data; the arranger editor keeps chain names and event names as `data-i18n-user` in its lists and
  selects and translates its flatten and context menus; the Drum Map Setup keeps map names, pitch labels, instrument and
  port output names and engine errors as user data and translates its invalid-value message; the MIDI SysEx Editor marks
  its message and byte values as user data. `tests/localizeddialogs_ui_tests.cpp` audits the crossfade editor's fields
  and options, the arranger editor's toolbar, lists, context menu and flatten options, the Drum Map Setup with an
  instrument output option and the MIDI SysEx Editor in pseudo mode.
- **Audio Connections.** `resources/ui/audio-connections.rml` takes its titles, page tabs, toolbar buttons, column
  headings, tooltips, row actions and preset choices from the table (`audioConnections.*`, `common.*`, `bus.*` and
  `format.*`); the Group/Effect output lists take their fixed No Bus entry from it too, through
  `gnubase.ui.connectionOutputs`. Bus, track, device, port and preset names stay user data: the options that carry them
  are marked `data-i18n-user` option by option, with the fixed Not Connected, Select Preset and No Bus entries still
  audited, and the port labels keep the port name in translated Hidden and Missing templates. Bus formats use the shared
  format labels and an engine error shows in a `data-i18n-user` element. `tests/localizeddialogs_ui_tests.cpp` audits
  the dialog's Inputs, Outputs, Group/Effect and Control Room pages, a user preset, hidden, missing and assigned ports,
  a child bus and its mapped group child and the list's context menu in pseudo mode.
- **MIDI device manager and device panels.** The MIDI device manager, Import MIDI Devices and Device Panel take
  their titles, labels, buttons, tooltips, options and Lua messages from the table (`midiDevices.*`,
  `importMidiDevices.*`, `devicePanel.*` and `common.*`). Device, bank, folder, patch, port and panel names stay
  user data, marked on their own options, rows or `data-i18n-user` spans, so fixed entries such as Not Connected,
  All Banks and the template options remain audited; engine errors show in a `data-i18n-user` span and the
  manager's validation messages come from the table. `tests/localizeddialogs_ui_tests.cpp` audits the manager with
  its patch tree, assignment and output options and validation message, Import MIDI Devices and Device Panel with
  its controls, no-output message and empty-panel placeholder in pseudo mode.
- **Instrument panel and sound presets.** The built-in instrument panel's window and document title, toolbar buttons,
  tooltips, program list, Functions menu and parameter context menu take their text from the table (`instrumentPanel.*`,
  `inserts.*` and `common.*`). Track, instrument, parameter, program and option names come from the engine and stay as
  supplied, marked `data-i18n-user` on their own elements and options. Instrument Sound Presets takes its document
  title, heading, labels, filter options, buttons, tooltips, empty-list text and messages from the table
  (`instrumentPresets.*` and `common.*`); preset and filter attribute values are user data marked option by option,
  hosted plugin presets included, missing sample files sit in a `data-i18n-user` span, and engine errors and a failed
  plugin job's error in another.
  `tests/instrumentrack_ui_tests.cpp` audits the panel, its Functions menu and the
  browser, saving, setting and clearing the default, renaming, a refused name and removing in pseudo mode.
- **Color setup dialogs.** Project Colors Setup and the Event Colors Setup dialogs take their titles, tab names,
  labels, buttons and options from the table (`projectColors.*`, `eventColors.*` and `common.*`). The project's color
  names in the list are user data, marked `data-i18n-user`, as are the names of inserted, duplicated and preset
  colors; the tint prefixes, a new color's name and the event colors' scheme titles, velocity ranges, pitch classes,
  voices, grid positions and channel labels come from the table, the last with their numbers as named arguments. The
  color picker's labels come from `colorPicker.*`. `tests/color_tests.cpp` audits the project colors setup dialog on
  all three tabs with an inserted color and the event colors setup dialog for all six schemes in pseudo mode.
- **Chord track dialogs.** Create Chord Events and Map to Chord Track take their titles, labels, buttons and mapping
  modes from the table (`chordTrack.*` and `common.*`). Neither dialog has user data or text built in C++ or Lua.
  `tests/localizeddialogs_ui_tests.cpp` opens both from Project > Chord Track for a selected MIDI part in pseudo mode
  and audits their titles, labels and drop-down options.
- **MIDI Controller Setup.** `resources/ui/midi-controller-setup.rml` takes its title, labels, buttons, tree folders and
  Global choice from the table (`controllerSetup.*` and `common.*`). Its Lua translates the Control Changes, Registered
  Controllers and Assignable Controllers folders and the Bank entries with the bank number as a named argument;
  controller labels stay user data as a whole row, and MIDI device names stay user data marked option by option, so
  that the Global choice and the tree folders remain audited. `tests/controllernames_ui_tests.cpp` audits the dialog in
  pseudo mode with hidden and visible controllers, a named controller and an opened bank.
- **MIDI function dialogs.** Transpose Setup, MIDI Merge Options, Dissolve Part, Velocity, Delete Notes and Restrict
  Polyphony take their titles, field labels, note names, scales, velocity types, options and validation messages from
  the table (`midiFunctions.*` and `common.*`), including the title bar Lua sets for the chosen function and the OK or
  Process button. Engine errors stay as the engine words them in a `data-i18n-user` span.
  `tests/midifunctions_ui_tests.cpp` opens all six dialogs in pseudo mode, audits their titles, text and options, and
  checks the translated validation message in Restrict Polyphony.
- **Editor windows and dialogs.** The tempo track editor, the Tempo Detection and Grid Settings dialogs, the Fade
  editor, Detect Silence and the sample editor's Shared Copies dialog take their labels, tooltips, options and messages
  from the table (`tempoEditor.*`, `tempoDetection.*`, `gridSettings.*`, `fadeEditor.*`, `detectSilence.*`, `analysis.*`
  and `sampleEditor.*`); the on-screen keyboard and the sample editor give their documents translated titles, and the
  on-screen keyboard marks the computer key labels as `data-i18n-user`. The editor window's reduced File, Edit and
  Window menus take their labels from `menu.*`, `menu.edit.selectAll`, `menu.edit.selectNone` and `windowMenu.windows`.
  The analysis job translates its progress and cancelled messages before the job starts, since a call into the engine
  from a progress handler can take the job's end event, which its outer update would then overwrite. The windows' native
  titles come from the table (`markers.title`, `onscreenKeyboard.title`, `tempoEditor.title`, `arrangerEditor.title`,
  `channelSettings.title`, `sampleEditor.title`, `editor.window`, `mixer.title` and `mixer.titleNumbered`), and the undo
  step names the UI gives its `history.transaction`s come from `undo.*`, as described below. The controller lanes' text
  comes from the table (`controllerLane.*`) while their engine errors still use English; the editor windows and dialogs
  are audited by `tests/localizeddialogs_ui_tests.cpp` in pseudo mode, including a selected tempo event, a signature
  event, a user preset, the length error message and a Detect Silence analysis.
- **Key and drum editors.** The key, drum and in-place editors take their toolbar sections, tool and setting tooltips,
  info line labels, menus, ruler time format menu and drum sound list titles from the table (`keyEditor.*`,
  `keyEditorMenu.*`, `editor.setup`, `undo.field.*`, `trackLoop.*`, `toolbar.*`, `lineMode.*`, `autoScroll.*`,
  `gridType.*`, `objectSelection.*`, `drumMaps.*`, `timeFormat.*`, `menu.*` and `common.*`), as do the shared track loop
  controls and setup panes. The info line's displayed values and a drum sound's value fields are engine data marked
  `data-i18n-user`; note values in the Length Quantize menu and drum map names, sound names and pitch labels are user
  data marked option by option or in spans, so that the fixed Quantize Link, Drum-Map Link, No Drum Map, drum map menu
  items and output choices stay audited. `tests/keyeditor_ui_tests.cpp` and `tests/drumeditor_ui_tests.cpp` audit the
  key and drum editors' toolbars, info lines, rulers, drum sound fields and every menu in pseudo mode.
  `tests/midieditor_tests.cpp` audits the editors' shared toolbar, their part editing and active part menus with the
  search field's placeholder, the chord editing section with a recognized chord and the Visibility tab's rows, and
  `tests/inplaceeditor_ui_tests.cpp` the in-place editor's multiple part controls and their menus, both in pseudo mode.
- **Sample editor.** The sample editor's C++-built toolbar and its inspector take their text from the table
  (`sampleEditor.*` and `editor.audition`, with the shared `toolbar.*`, `playMode.*`, `menu.edit.*`, `audioProcess.*`,
  `infoLine.*`, `common.*` and `note.*` entries): the tools, the Window Layout's parts, the Preview controls, snap, grid
  and zoom, the Range, Process, Hitpoints, Warp and Pitch sections with the options of Convert Hitpoints to MIDI Notes,
  the regions toolbar, the info line's labels and the process, level, zoom, beats and pitch snap menus. The markup
  carries the ids in `data-i18n` and `data-i18n-title` attributes and `ui::localize` translates it once it is in place;
  the text that the loops build is looked up as it is built, and the grid type and its menu come from
  `gridTypeMessageId`. The pitch and hitpoint detection messages name their error as an argument, in a `data-i18n-user`
  span, and the info line's readouts, the level axis and a region's name are user data. A note value in the Beats menu
  has no id, since it reads the same in every language. `tests/sampleeditor_ui_tests.cpp` audits the toolbar, the info
  line, the inspector's sections, a region's row and every menu in pseudo mode.
- **Audio part editor.** `ui::AudioPartEditor` takes its toolbar and info line, the section labels that its setup panes
  show and the menus it builds from the table (`audioPartEditor.*`, `editor.audition*`, `nudgeStep.*` and `undo.*`, with
  the shared `toolbar.*`, `keyEditor.*`, `objectSelection.*`, `nudge.*`, `timeFormat.*`, `gridType.*`,
  `infoLine.*` and `menu.edit.*` entries): the tools with their titles and short labels, the nudge buttons, the snap,
  grid type, nudge settings, sizing, solo mode, warp mode, ruler format and auto-scroll menus, and the undo steps that
  the Comp and Time Warp tools name. The setup panes are translated when they are added, since they come after the
  document's own pass. `tests/audioparteditor_ui_tests.cpp` audits the toolbar, the info line, both setup panes and
  those menus in pseudo mode.
- **Info line.** `ui::InfoLine` (`src/ui/infoline.cpp`), the strip `#info-line` that the project window and the
  floating windows show ([inspector.md](inspector.md)), takes its fields' labels, tooltips, button texts and its setup
  pane's section names from the table (`infoLine.*`): the line's own event, marker, arranger event, note, automation
  point, time signature and selection range fields, each with the label its state gives it, such as Description and
  Position for a marker, Sign. and Bar for a signature and Range Start, Range End and Range Length for a range, and
  the Global Transpose button's Independent and Follow. The fields' readouts are engine data marked `data-i18n-user`,
  as are the track names of Top Track and Bottom Track, the pitch names of Root Key and the installed extensions'
  names in Extension, so that the fixed No Extension entry beside them stays audited.
  `tests/infoline_ui_tests.cpp` audits the line and its setup pane in pseudo mode with nothing selected, a part, a
  marker, a time signature event and a range.
- **List editor.** `ui::ListEditor` (`src/ui/listeditor.cpp`, [list-editor.md](list-editor.md)) takes its toolbar's
  tool buttons and tooltips, its status line's fields, the event list's columns, the filters bar, the tools, its menus
  and the buttons that show their choices from the table (`listEditor.*`), sharing the entries that the project
  window's toolbar, its snap type and ruler format menus and the key editor's shared controls have (`toolbar.*`,
  `snapType.*`, `timeFormat.*`, `keyEditor.soloEditor`, `keyEditor.soloEditorMode`, `keyEditor.soloAllParts`,
  `keyEditor.soloFollowsMode`, `keyEditor.lengthQuantize`, `keyEditor.quantizeLink` and `editor.setup`). A filter
  button's tooltip names its event type through a named argument (`listEditor.hideType`), and a user focus preset's
  name is user data marked on the toolbar button that shows it, as are the controllers' names and numbers that the rows
  show and their tooltips and the status line's values. `tests/listeditor_ui_tests.cpp` audits the toolbar, the filters
  bar, the status line, the columns and every menu in pseudo mode.
- **Undo step names.** The undo steps the UI names itself come from the table: every `history.transaction` the UI sends
  and every step `EngineBinding::sendStep` carries takes its description from a `undo.*` message, looked up where the
  edit happens, such as `m_strings.text("undo.changeNotes")`. Ones built from parts take named arguments, such as
  `undo.changeMarker` ("Change Marker {field}"); the list editor's step names are whole messages per action and target
  (`undo.addEvents`, `undo.addNotes`, `undo.addControllers` and the remove and change ones), and the dialogs' Lua looks
  its step up in the table (`undo.dialog.*`) through `gnubase.ui.translate`. The chord pads', the sampler's and the
  drum machine's panels name their steps too (`undo.changeChordPads`, `undo.changeDrumMachine`,
  `undo.readAutomation`), as do the sampler's envelope edits (`undo.addEnvelopeNode`, `undo.deleteEnvelopeNode`,
  `undo.deleteEnvelopeNodes`, `undo.duplicateEnvelopeNodes`, `undo.pasteEnvelopeNodes`, `undo.replaceEnvelopeNodes`,
  `undo.invertEnvelopeLevels`, `undo.reverseEnvelopeTimes`, and a dragged node's `undo.moveEnvelopeNode` with the Time
  and Level fields' `undo.changeEnvelopeNodeTime` and `undo.changeEnvelopeNodeLevel`). Left English are the pattern
  editor's panel step names, the steps the engine names itself from a lone command's name, and command descriptions.
  The History panel shows what `history.get` returns, so it shows the UI's steps translated.
- **Profile Manager.** Edit > Profile Manager takes its title, labels, buttons and messages from the table (`profiles.*`
  and `common.*`), and its Import and Export native file dialog titles and filter names too. Profile names stay user
  data: in the list, in the active row's translated suffix and in the next-active and unfinished-switch messages, with
  each name in a `data-i18n-user` span and an engine error in another. `tests/profiles_ui_tests.cpp` audits the manager
  in pseudo mode with an added profile, a taken name's error, the Activate Profile message, the unfinished-switch
  message and both file dialogs.
- **Import Options dialog.** The Import Options dialog for audio files (`resources/ui/import-options.rml`) takes its
  title, labels, drop-down choices and buttons from the table (`importOptions.*` and `common.*`). Its check boxes and
  the file-import settings they set stay as they are. `tests/localizeddialogs_ui_tests.cpp` audits the dialog in pseudo
  mode with a saved project and two audio files.
- **Docking strip items and setup preset dialog.** Dock at Top, Dock at Bottom and Float in Window, and the grip's Drag
  to the Top or Bottom tooltip, take their text from the table (`docking.*`), both in `resources/ui/strip-window.rml`
  and in the items `ui::Docking` adds to strip context menus, which takes the table in its constructor, as does Open in
  Separate Window in the zones' tab menus. The setup preset
  dialog (`resources/ui/setup-preset.rml`) takes its title and label from `setup.savePreset` and `common.name` with its
  `common.cancel` and `common.ok` buttons. `tests/localizeddialogs_ui_tests.cpp` audits the project window's strips and
  setup menus with the grip tooltip and dock items, the Save Preset dialog and a floating strip's `#strip-menu` in
  pseudo mode.
- **Spectrum Analyzer.** `resources/ui/spectrum-analyzer.rml` takes its document title, title bar, Zoom and Close from
  the table (`spectrum.*` and `common.*`), and its Lua writes the channel names, All Channels choice, frequencies, note
  names, levels and the reference difference from `spectrum.*` with their numbers as named arguments. Detect Silence,
  Statistics and the Spectrum Analyzer take their native window titles from the table too (`detectSilence.title`,
  `statistics.title` and `spectrum.title`). `tests/localizeddialogs_ui_tests.cpp` audits the Spectrum Analyzer with a
  stereo clip, both channels, All Channels and a reference difference in pseudo mode.
- **Hub Settings.** `resources/ui/hub-settings.rml` takes its title, headings, labels, buttons and fixed Projects page
  list names from the table (`hub.*`, `start.*` and `common.*`), and its Browse... and Add User Location... folder
  dialogs take their titles from it too. User location paths in the list stay user data, marked `data-i18n-user` on
  their rows, so the fixed Recent Projects and Project Templates rows remain audited. `tests/projectfiles_tests.cpp`
  audits the dialog in pseudo mode with a recent project, a template and a user location, and opens both folder dialogs.
- **Quantize panel.** `ui::QuantizePanel` takes the text of the toolbar's Quantize section and of the quantize panel
  from the table (`quantize.*`): labels, tooltips, buttons, units, and the grid type, tuplet, Pre-Q and Max. Move menus.
  Its markup has the ids in `data-i18n` attributes, which `ui::localize` reads. The presets' names, the engine's own
  included, and the hitpoint tracks' names are marked `data-i18n-user`. `tests/quantize_ui_tests.cpp` audits the panel
  and its menus, and `tests/localizeddialogs_ui_tests.cpp` the toolbar's section, in pseudo mode.
- **Instrument rack.** `ui::InstrumentRack` takes its toolbar, sections, buttons, tooltips, lists and menus from the
  table (`instrumentRack.*`, with the entries it shares with the instrument panel in `instrumentPanel.*`). The names of
  tracks, instruments, factory programs, plugin categories and collections are user data: `widgets::markUserOptions`
  marks a drop-down list's options that have a value, so that its fixed first entry, such as No Program, stays audited.
  `tests/instrumentrack_ui_tests.cpp` audits the empty rack, one with a loaded and an empty entry, and its menus in
  pseudo mode.
- **Automation panel.** `ui::AutomationPanel` takes both of its pages from the table (`automationPanel.*` and
  `automationMode.*`); the tooltips of the Fill, Suspend and Show buttons name their option or parameter group as an
  argument. `tests/automationpanel_ui_tests.cpp` audits the pages in pseudo mode.
- **Chord pads.** `ui::ChordPadsPanel` takes its toolbar, settings panes, chord assistant pages and chord editor buttons
  from the table (`chordPads.*`), including the note names and the chord editor's labels. Pad chord symbols, degrees,
  keys and voicings, player names, user presets, track names, MIDI ports and the pattern's name stay user data, marked
  `data-i18n-user` on their spans or option by option, so fixed entries such as No Track, All MIDI Inputs and the
  built-in presets remain audited. The pattern information and its refusal show the pattern name or error in a
  `data-i18n-user` span, and the voices count uses a plural entry. `tests/chordpads_ui_tests.cpp` audits the pads, every
  settings pane, the assistant and the chord editor in pseudo mode.
- **Sampler panel.** `ui::SamplerPanel` takes its toolbar, marker and handle tooltips, ruler formats, envelope editors,
  envelope context menu and messages from the table (`sampler.*`). The section headings and marker labels translate,
  while parameter names and their options from `processor.list` stay user data, marked `data-i18n-user` on their labels
  and controls. Engine errors in the message field combine a translated prefix with the error in a `data-i18n-user`
  span, with the field marked user data while it shows one. `tests/sampler_ui_tests.cpp` audits the panel, its empty
  state, an open envelope and the envelope context menu in pseudo mode.
- **Drum machine panel.** `ui::DrumMachinePanel` takes its empty-state prompt, editing page names, toolbar buttons and
  titles, pad controls and messages from the table (`drumMachine.*`). Pad names are user data marked in their spans,
  project colors are marked option by option so fixed entries such as No Color remain audited, and parameter names and
  options from `processor.list` stay user data marked on their labels and controls. Engine errors show a translated
  prefix with the error in a `data-i18n-user` span. `tests/drummachine_ui_tests.cpp` audits the panel, its pages and the
  empty state in pseudo mode.
- **Pattern editor.** `ui::PatternEditor` takes its toolbar, pattern management menu, length, resolution and direction
  menus, inspector sections and generator controls, step lane controls, parameter lane and messages from the table
  (`pattern.*`); `ui::MidiEditor` passes the table on. Pattern names, lane names and the selected note value are user
  data marked `data-i18n-user`, while fixed menu entries and buttons beside them remain audited.
  `tests/patterneditor_ui_tests.cpp` audits the editor, its inspector, its parameter lane and all four menus in pseudo
  mode.
- **History panel.** `ui::HistoryPanel` takes the column headings, the initial state's row and the Done and Undone
  states from the table (`history.*`). Each step's action and time, and the details typed into its field, stay as the
  engine and the user supply them, marked `data-i18n-user`. `tests/historypanel_tests.cpp` audits the panel in pseudo
  mode with the initial state, steps, a done state and an undone state.
- **Meter display.** `ui::MeterPanel` takes its labels, buttons, readout units, alignment level options, threshold
  fields and settings pane from the table (`meter.*` and `common.save`/`common.remove`), with the readouts' values as
  named arguments. Scale names in the scale list are user data, as in the preferences, and saved measurement presets
  are user data marked option by option so that No Preset stays audited. `tests/meterpanel_tests.cpp` audits the master
  and loudness pages, the settings pane with a saved preset, the readout units and the silence in dB and dBTP in
  pseudo mode.
- **Track list.** The track list's rows, controls, automation rows, Switch Presets menu, automation parameter selector
  and the meters' clipping indicator take their text from the table (`trackList.*` and `undo.muteTracks`,
  `undo.soloTracks`, `undo.recordEnableTracks`, `undo.monitorTracks` and `undo.writeAutomationOfTracks`, with the shared
  `timeFormat.*`, `automation.*`, `automationPanel.freezeTrim`, `addTrack.notConnected`, `addTrack.noBus`,
  `instrumentPanel.noProgram`, `common.off` and `midiDevices.program`). Track, version, preset, marker, chain,
  instrument, program, port, device and parameter names stay user data, marked on their rows, spans or options, so fixed
  entries such as Not Connected, No Track, No Program, Off and No Presets stay audited. The row and automation titles
  are `data-i18n-title` attributes that `ui::localize` translates, and `ui::TrackMeters` takes the table for the clip
  mark's tooltip. `tests/tracklist_tests.cpp` audits the rows with every track type and control, versions, automation
  and presets, both preset menus, the parameter selector with a plugin's parameters and the undo step names in pseudo
  mode.
- **Tests.** `tests/stringtable_tests.cpp` covers English lookup, empty text, repeated and reordered arguments, Unicode
  and markup characters in arguments, single-pass substitution, zero/one/many and the maximum count, pseudo-localized
  plain and plural messages, toggling back to English, missing ids, incorrect lookup kinds, missing and unused
  arguments, reserved counts, catalog validation and the shipped English catalog. It also checks that unknown ids remain
  visible and warn once across both lookup kinds and mode changes. `tests/localization_tests.cpp` scans literal
  `text`/`plural` calls, Lua `translate` calls and RML localization attributes in UI sources and feature documentation
  against the English table. Keep lookup ids literal; in Lua, put the literal `id` first. The same file checks safe RML
  text insertion, nested localized elements, unknown ids and Lua argument validation, and runs the console in pseudo
  mode through UI automation at 1024 by 600, before and after Reload and with an empty script list. The audit rejects
  untranslated words and unknown ids in visible text, tooltips and drop-down options while skipping marked user data,
  option by option for a list's options, and negative tests verify that it detects failures. `tests/app_tests.cpp`
  checks startup mode parsing and help. `tests/localizeddialogs_ui_tests.cpp` opens each migrated tempo, signature, bar,
  setup preset, Spectrum Analyzer, import options, project file, pool, CC Automation Setup, export, render, track, link
  group, snapshot, channel latency, workspace, zoom preset, lock record, Max. Record Time, click pattern, metronome
  setup, Audio Connections, preferences and key commands dialog and window in pseudo mode as a user would, at 1024 by
  640 (1200 by 700 for the mixer dialogs), and audits its document title, text, tooltips and drop-down options with the
  same checks (`tests/testutils/pseudoaudit.h`). The export test covers the format options, a saved preset, a recent
  path, queue details and progress at several stages; the render tests cover Render Tracks and Render Selection; the
  mixer test covers the VCA fader list, the VCA Fader Automation question, the snapshot warning and the latency
  overview's rows and title with the channel's name; the recording and click test covers both Lock Record questions, the
  remaining time, the click pattern heading, stored message, count error and user data in its list, and every Metronome
  Setup tab with an output bus, instrument track, unavailable port, saved pattern and validation message. The Audio
  Connections test covers its five pages with assigned, hidden and missing ports, a saved preset, a surround bus, its
  child and a group child, external effects, the list's context menu and an engine error. The MIDI device test covers
  the manager's installed devices, output and template options, patch tree, assignment select, patch editor and
  validation message, Import MIDI Devices' device list and Device Panel's controls, no-output message and empty-panel
  placeholder. The preferences test covers every page with a saved preset, the tool modifiers question, a validation
  message and the preset name message; the key commands test covers a selected command's keys and description, a
  conflicting key assignment message, Press Key, the Remove and Defaults questions, and macros with their name conflict
  message; the channel settings test checks the window's document title. The docking test opens the toolbar's Save
  Preset dialog and a floating strip's menu; the Spectrum Analyzer test covers a stereo clip's channel selector, All
  Channels, the values under the mouse and a reference difference. The start screen test opens it with a template, a
  recent project, a user location and the Project Location fields, and opens each list's context menu; the transport
  test opens the panel, the time format and Tap Tempo menus, the setup pane and the time display window; the project
  window test audits the menu bar, the migrated toolbar sections, the status line, the transport bar and the Workspaces,
  Window, window layout and toolbar setup menus, and the File, Edit, Media, Project, Audio and MIDI menu tests open each
  menu and all 24 of its submenus in turn through the id of the item that holds each submenu, checking the count, with a
  user macro, the example scripts and two track versions so that user data sits beside fixed items, skipping
  `.menu-keys` spans because they show key bindings; the Transport and Studio menu tests open all 9 of their submenus,
  and the remaining menus test opens the track list and event display context menus, the toolbar's pop-up menus and the
  Automation Functions menu, and opens the Add and Rename Configuration dialogs with a configuration name and a
  name-taken message in pseudo mode; the Windows dialog is audited with the script console open.
  `tests/instrumentrack_ui_tests.cpp` audits the instrument panel, its Functions menu and the sound preset browser in
  pseudo mode, including the empty library, saving, the default preset messages, renaming, a refused name and removing.
  `tests/color_tests.cpp` opens the project colors setup dialog at 1024 by 640, audits its three tabs with an inserted
  color, and opens the event colors setup dialog for all six schemes at 1024 by 640 and a dp ratio of 0.7, checking the
  document titles, rows, headings and color picker labels. `tests/keyeditor_ui_tests.cpp` and
  `tests/drumeditor_ui_tests.cpp` audit the key and drum editors' toolbars, info lines, rulers, drum sound fields and
  every menu in pseudo mode. Existing font tests remain in `tests/fonts_tests.cpp`, and console behavior in
  `tests/scripts_ui_tests.cpp` and `tests/lua/ui/scripts.lua`. `tests/controllernames_ui_tests.cpp` audits the MIDI
  Controller Setup dialog in pseudo mode with hidden and visible controllers, a named controller and an opened bank.
  `tests/profiles_ui_tests.cpp` audits the Profile Manager in pseudo mode with an added profile, a taken name's error,
  the Activate Profile message, the unfinished-switch message and both file dialogs. The MIDI function pseudo audit is
  in `tests/midifunctions_ui_tests.cpp` and covers all six MIDI menu dialogs and their validation message. The chord
  pads, sampler panel, drum machine panel and pattern editor audits are in `tests/chordpads_ui_tests.cpp`,
  `tests/sampler_ui_tests.cpp`, `tests/drummachine_ui_tests.cpp` and `tests/patterneditor_ui_tests.cpp`, covering every
  pane, the assistant and chord editor, empty states, envelopes and context menus, the editing pages and all pattern
  menus. `tests/trackversions_ui_tests.cpp` audits the Track Versions pop-up menu at a track's name in pseudo mode, and
  `tests/localizeddialogs_ui_tests.cpp` the project window's zone tabs and tab menu, the floating panel window's native
  and document titles, the markers, on-screen keyboard, tempo track and arranger windows' native titles, and a UI-named
  undo step after removing a selected track, all in pseudo mode; `tests/tempocontrols_ui_tests.cpp` checks the Tap Tempo
  message's English and pseudo lookups. `tests/mixerwindow_tests.cpp` audits the mixer window's toolbar, strips, menus
  and Visibility, Zones, History and Snapshots tabs in pseudo mode, `tests/channelsettings_tests.cpp` audits the channel
  settings window, its layout pane and Functions menu, and `tests/tracklist_tests.cpp` audits the track list's rows,
  controls, menus, automation rows and undo step names in pseudo mode. `tests/infoline_ui_tests.cpp` audits the project
  window's info line and its Set up pane with nothing selected, a part, a marker, a time signature event and a selection
  range, and `tests/listeditor_ui_tests.cpp` audits the list editor's toolbar, filters bar, status line, columns and
  every menu in pseudo mode, checking the buttons that show the chosen event type, length, snap type and colors, and
  `tests/sampleeditor_ui_tests.cpp` and `tests/audioparteditor_ui_tests.cpp` audit the sample editor's and the audio
  part editor's toolbars, info lines, sections, setup panes and menus in pseudo mode, and
  `tests/controllerlanes_ui_tests.cpp` audits the controller lanes' names, their headers' controls, the footer's buttons
  and every lane menu there, with a lane of a controller whose name stays the user's and an articulation lane's names.
  `tests/poolpanel_tests.cpp` audits the pool panel's toolbar, its message line, its column headers and rows and its
  View/Attributes menu in pseudo mode, with a missing clip and an external one. `tests/localizeddialogs_ui_tests.cpp`
  checks the titles and the filter names of the OS's file and folder dialogs in pseudo mode, one per command that opens
  one: Open Project, Save Project As, Back up Project, Import Medium, Import Audio Files, Import Audio from Video File,
  Import and Export MIDI File, Quick Audio Export, Import Tracks, Export Selected Tracks, the AAF and OMF imports, the
  key commands files and assignments, the MIDI devices' setup file, Load Drum Map, the mixdown's and the video export's
  folders.
  The text this slice moved to the table is audited where it shows: `tests/signaturetrack_ui_tests.cpp` asks the click
  pattern questions without a selected event, without a copied pattern and into another signature, and audits the plus
  signs' tooltips, in pseudo mode; `tests/color_tests.cpp` audits the color menu's reset item with tracks and with an
  event selected; `tests/projectfiles_tests.cpp` audits the notice after a save that left a missing media file out,
  with the file's name in the span that the audit leaves as it is; `tests/mixerwindow_tests.cpp` drags a panner knob and
  `tests/extensions_ui_tests.cpp` makes an extension permanent, both checking that the step the UI names is the
  table's. `tests/app_tests.cpp` checks the safe start mode's questions against the table and in pseudo mode, which is
  all a test can see of the message boxes that come before the UI. `tests/adm_ui_tests.cpp` audits the ADM authoring
  window in pseudo mode, with its toolbar, the object list's headings and the objects and bed it shows.
