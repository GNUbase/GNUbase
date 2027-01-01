# A modulator's control panel: its preset browser, its toolbar, its event received indicator, and the drag's undo step (#187)

## What and why

This is the fix round of the control panel that the Modulators tab opens with Open in Separate Window (reference
manual pp. 1068-1069).

- **The preset browser lists a type's presets again.** Every preset that a modulator loads makes the engine emit
  `modulator.presetsChanged`, and the panel then drops what it read of the types' lists and reads them again. The
  browser took what was in them at the click, so right after Load previous/next Program it showed "This modulator type
  has no presets yet." and stayed so, since nothing fills an open browser. It is filled again whenever the type's list
  arrives, and for none while it is being read, and it says that the type has no presets only once a list has been read.
- **The toolbar fits the panel's window.** That window is 440 dp wide and the toolbar doesn't wrap: the A/B settings'
  texts, "Switch to B Setting" and "Apply Current Settings to A and B", filled about 435 dp with the two automation
  buttons, and the indicator, the two arrows and Preset Browser needed about 160 dp more. The two arrows are icon-only
  buttons now, as in the effects' panels, and the A/B buttons carry the settings' short names, "A"/"B" for the bank that
  is active and "A→B"/"B→A" for the one that Apply Current Settings copies them to, with the long texts in their
  tooltips, which is how the effects' panels' A/B buttons read. A test at dp ratio 1 checks that every button of that
  window's toolbar ends inside it, in English and in the pseudo language, whose texts are a third longer; the other
  tests' dp ratio of 0.5 cannot see an overflow.
- **The event received indicator lights at what reaches the modulator.** It read the MIDI input setting of the
  modulator's own track, so on an audio track it lit at every key of every keyboard though none reach the modulator, and
  the notes that do reach it, those of the track that triggers it or of its own instrument track, didn't light it while
  the project played. It shows `meter.get`'s `midiActivity` of the trigger track's channel, or of the modulator's own as
  an instrument track, through `ui::MidiActivityLights`, as the instrument rack's and panels' indicators do, so it lights
  for 100 ms of audio at a note-on or a controller that the channel plays, and a mute keeps it out. `listen`, `received`,
  `readPorts` and their members, and the panel's `midi.activityListen` and `midi.port` calls, are gone.
  `midiActivity` was false for a MIDI track, which has no instrument to ask; `ChannelStrip::process` publishes it from the
  notes and controllers a MIDI track's strip plays, after its mute, so a trigger track lights the indicator while the
  project plays.
- **Where a modulator stands in its type's presets belongs to the project.** `modulator.loadPreset` and
  `modulator.stepPreset` remembered the last preset by the modulator's id, and another project uses those ids: the place
  is now the project model's, dropped when a project is made or loaded, as the clipboards are.
- **A control panel's type label no longer drags.** The tab's label drags the modulator to another slot or out of the
  panel, which removes it (pp. 1072, 1077), but a control panel has one slot and a small window, so letting go outside it
  removed the modulator at a slip. The manual names the tab and the Modulators window only (p. 1077). The control
  panel's label keeps its text and loses the drag and the tooltip that says it drags.
- **A drop behind the last modulator takes no undo step.** Letting go on an empty slot behind the last modulator moved it
  to the end, where it already was: the slot is limited to the last modulator's before the place is compared.
- **The browser's preset names are user data** (`data-i18n-user`), which the pseudo-language audit expects of them.
- **`de.json` keeps the English order** of the modulators' eight new texts, which stood after `modulators.graphShapeTip`
  and not before `modulators.graphTip` as in `en.json`.
- **The tests wait for elements, not for the engine.** The drag test and the preset test waited for `modulator.list` and
  the presets through the engine, and the drag test then dragged by slot number; they wait for the names in the panel's
  slots, and for the browser's rows and the frequency the panel shows.

## Shared styles and the theme session

This branch changes no theme, no `tools/skin/generate.py`, no `resources/themes`, no `resources/styles/base.rcss`, no
`tests/theme_tests.cpp` and no `docs/features/themes.md`: `git diff origin/main...HEAD --stat` names none of them. It adds
no color, size or widget style of its own: the toolbar's buttons are the shared `icon-only` class and the panel's own
`resources/styles/modulatorspanel.rcss`, which this round leaves as it was.

## Not yet

- **`.modulator-slot.drop-target` has no rule in the shared styles.** The code sets that class on the slot that a drag
  would drop the modulator on, and no style sheet gives it a look, so a drop target shows nothing. It is one rule for
  the themes to add, which this branch leaves to #3365's session.

## Tests

- `tests/modulatorspanel_ui_tests.cpp`: the control panel's presets test now waits for the browser's two rows and for the
  frequency element, and checks that a program's load leaves the open browser listing the type's presets again and no
  "no presets" text; a new test lights a control panel's indicator from the MIDI activity of its own instrument track's
  channel and of the MIDI track that triggers it, lets it go out after 100 ms of audio, and checks that an audio track's
  panel lights nothing; a new test at dp ratio 1 checks the toolbar's buttons end inside the 440 dp window, in English and
  in the pseudo language; the drag test waits for the names in the panel's slots and checks that a drop on an empty slot
  behind the last modulator takes no undo step; the A/B settings' test reads the toolbar's short names.
- `tests/modulators_tests.cpp`: a project that is made starts the modulator of the same id at the first preset again.
- `tests/meter_tests.cpp`: a MIDI track's own `midiActivity` lights for the notes it plays and goes out after 100 ms.
- Ran and green: every test of `tests/modulatorspanel_ui_tests.cpp`, `tests/modulators_tests.cpp` and
  `tests/meter_tests.cpp`'s MIDI activity test, `ctest -R "modulator|Modulators"` twice, the localization order test
  `every translation shipped fits the English messages, in their order`, and the changed UI tests many times with
  `--repeat until-fail`, one run of them beside another; `tools/format.sh`, `tools/tidy-changed.sh` and
  `tools/keyword-scan.sh`.

Part of #187
