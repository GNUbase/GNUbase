// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/inspector.h"

#include "engine/document/document.h"
#include "engine/midi/modifiers.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "platform/text.h"
#include "ui/cursors.h"
#include "ui/midipatches.h"
#include "ui/signaturetrack.h"
#include "ui/transposetrack.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Elements/ElementFormControlTextArea.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// An arranger step's repeat modes (reference manual p. 407), as arranger.setChain takes them.
		constexpr std::array<std::pair<const char*, const char*>, 3> g_arrangerModes = {{
			{"normal", "Normal"},
			{"repeatForever", "Repeat Forever"},
			{"pauseAfterRepeats", "Pause After Repeats"},
		}};

		// The track's name above the sections, which the docking system shows, hides and orders (sections="inspector").
		const char* const g_rml =
			R"(<div class="inspector-header"><span class="inspector-color"/>)"
			R"(<textdisplay class="display inspector-name" control="name")"
			R"( title="Track Name"/><button class="inspector-edit" title="Edit Channel Settings">e</button></div>)"
			R"(<div class="inspector-empty">No Track Selected</div>)"
			R"(<div class="inspector-sections" sections="inspector">)"
			R"(<div class="inspector-section" section="basics" label="Basics">)"
			R"(<button class="section-header">Basics</button><div class="section-body">)"
			R"(<div class="inspector-buttons">)"
			R"(<button type="toggle" class="toggle mute" control="mute" title="Mute">M</button>)"
			R"(<button class="toggle solo" control="solo" title="Solo">S</button>)"
			R"(<button class="toggle listen" control="listen" title="Listen">L</button>)"
			R"(<button type="toggle" class="toggle record" control="record" title="Record Enable">)"
			R"(<svg class="icon" src="../icons/track-record-arm.svg"/></button>)"
			R"(<button type="toggle" class="toggle monitor" control="monitor" title="Monitor">)"
			R"(<svg class="icon" src="../icons/track-monitor.svg"/></button>)"
			// Freeze Channel (reference manual pp. 220, 991-993): lit while the track is frozen, and only audio and
			// instrument tracks have it.
			R"(<button type="toggle" class="toggle freeze" control="freeze" title="Freeze Channel">F</button>)"
			R"(<button type="toggle" class="toggle timeBase" control="timeBase" title="Switch Time Base">L</button>)"
			R"(<button type="toggle" class="toggle editInPlace" control="editInPlace" title="Edit In-Place">)"
			R"(<svg class="icon" src="../icons/tool-draw.svg"/></button>)"
			R"(<button class="inspector-retrospective" title="Retrospective Recording">)"
			R"(<svg class="icon" src="../icons/general-undo.svg"/></button>)"
			R"(</div>)"
			R"(<div class="inspector-row" row="volume"><span class="inspector-label">Volume</span>)"
			R"(<valuefield control="volume" min="-144" max="6" default="0" step="0.5" decimals="1" unit="dB"/></div>)"
			R"(<div class="inspector-row" row="pan"><span class="inspector-label">Pan</span>)"
			R"(<valuefield control="pan" min="-100" max="100" default="0" step="1" decimals="0"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" section="routing" label="Routing">)"
			R"(<button class="section-header">Routing</button><div class="section-body">)"
			R"(<div class="inspector-row" row="input"><span class="inspector-label">Input</span>)"
			R"(<select control="input" title="Input Routing"/></div>)"
			R"(<div class="inspector-row" row="output"><span class="inspector-label">Output</span>)"
			R"(<select control="output" title="Output Routing"/></div>)"
			R"(<div class="inspector-row" row="midiChannel"><span class="inspector-label">Channel</span>)"
			R"(<select control="midiChannel" title="MIDI Channel"/></div>)"
			R"(<div class="inspector-row" row="device"><span class="inspector-label">Device</span>)"
			R"(<select control="device" title="MIDI Device"/></div>)"
			R"(<div class="inspector-row" row="bank"><span class="inspector-label">Bank</span>)"
			R"(<textdisplay class="display" control="bank" title="Bank Selector"/></div>)"
			R"(<div class="inspector-row" row="program"><span class="inspector-label">Program</span>)"
			R"(<select control="program" title="Program Selector"/></div>)"
			R"(<div class="inspector-row" row="inputTransformer"><span class="inspector-label">Transformer</span>)"
			R"(<select control="inputTransformer" title="Input Transformer"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section collapsed" section="sends" label="Sends"/>)"
			R"(<div class="inspector-section" section="modifiers" label="MIDI Modifiers"/>)"
			R"(<div class="inspector-section" section="midiInserts" label="MIDI Inserts"/>)"
			R"(<div class="inspector-section" section="midiSends" label="MIDI Sends"/>)"
			R"(<div class="inspector-section" section="noteExpression" label="Note Expression"/>)"
			R"(<div class="inspector-section" section="quickControls" label="Quick Controls")"
			R"( contextmenu="inspector-quickcontrols-menu"/>)"
			R"(<div class="inspector-section" section="chords" label="Chords">)"
			R"(<button class="section-header">Chords</button><div class="section-body">)"
			R"(<div class="inspector-row" row="followChords"><span class="inspector-label">Follow</span>)"
			R"(<select control="followChords" title="Follow Chord Track"/></div>)"
			R"(<div class="inspector-row" row="followVoice"><span class="inspector-label">Voice</span>)"
			R"(<select control="followVoice" title="Single Voice"/></div>)"
			R"(<div class="inspector-row" row="followVoicings"><span class="inspector-label">Voicings</span>)"
			R"(<select control="followVoicings" title="This Track's Voicings"/></div>)"
			R"(<div class="inspector-row" row="followMaster"><span class="inspector-label">Master</span>)"
			R"(<select control="followMaster" title="Voicing Master Track"/></div>)"
			R"(<div class="inspector-row" row="liveInput"><span class="inspector-label">Live Input</span>)"
			R"(<select control="liveInput" title="Live Input"/></div>)"
			R"(</div></div>)"
			// The chord track's own settings (reference manual pp. 1329, 1333-1335).
			R"(<div class="inspector-section" section="chordTrack" label="Chord Track">)"
			R"(<button class="section-header">Chord Track</button><div class="section-body">)"
			R"(<div class="inspector-buttons">)"
			R"(<button type="toggle" class="toggle text" control="chordAdaptiveVoicings" title="Adaptive Voicings">)"
			R"(Adaptive</button>)"
			R"(<button type="toggle" class="toggle text" control="chordAutomaticScales" title="Automatic Scales">)"
			R"(Scales</button>)"
			R"(<button type="toggle" class="toggle text" control="chordAcousticFeedback" title="Acoustic Feedback">)"
			R"(Feedback</button></div>)"
			R"(<div class="inspector-row" row="chordVoicingLibrary"><span class="inspector-label">Voicings</span>)"
			R"(<select control="chordVoicingLibrary" title="Voicing Library"/></div>)"
			R"(<div class="inspector-row" row="chordVoicingStyle"><span class="inspector-label">Subset</span>)"
			R"(<select control="chordVoicingStyle" title="Voicing Library Subset"/></div>)"
			R"(<div class="inspector-row" row="chordOctaveOffset"><span class="inspector-label">Octave</span>)"
			R"(<valuefield control="chordOctaveOffset" min="-3" max="3" default="0" step="1" decimals="0")"
			R"( title="Octave Offset"/></div>)"
			// The Custom Voicing panel's piano options and range (p. 1335).
			R"(<div class="inspector-buttons" row="chordPianoOptions">)"
			R"(<button type="toggle" class="toggle text" control="chordAddRoot" title="Add Root Note">Root</button>)"
			R"(<button type="toggle" class="toggle text" control="chordDuplicateRoot" title="Duplicate Root">2x</button>)"
			R"(<button type="toggle" class="toggle text" control="chordFattenUp" title="Fatten Up">Fat</button></div>)"
			R"(<div class="inspector-row" row="chordLowestRoot"><span class="inspector-label">Lowest Root</span>)"
			R"(<valuefield control="chordLowestRoot" min="0" max="127" default="36" step="1" decimals="0")"
			R"( title="Lowest Root Note"/></div>)"
			R"(<div class="inspector-row" row="chordLowest"><span class="inspector-label">Lowest</span>)"
			R"(<valuefield control="chordLowest" min="0" max="115" default="52" step="1" decimals="0")"
			R"( title="Lowest Note"/></div>)"
			R"(<div class="inspector-row" row="chordHighest"><span class="inspector-label">Highest</span>)"
			R"(<valuefield control="chordHighest" min="12" max="127" default="84" step="1" decimals="0")"
			R"( title="Highest Note"/></div>)"
			R"(<div class="inspector-row" row="chordShift"><span class="inspector-label">Shift</span>)"
			R"(<valuefield control="chordShift" min="-480" max="480" default="0" step="1" decimals="0")"
			R"( title="Shift Chords in Ticks"/></div>)"
			R"(</div></div>)"
			// The arranger track's (reference manual pp. 405, 410-411, docs/features/arranger.md): Open Arranger Editor
			// beside its header, the Current Arranger Chain and Arranger Events lists, which showArranger fills, and
			// Jump Mode.
			R"(<div class="inspector-section" section="arranger" label="Arranger Track">)"
			R"(<div class="inspector-section-title"><button class="section-header">Arranger Track</button>)"
			R"(<button class="inspector-arranger-editor" title="Open Arranger Editor">E</button></div>)"
			R"(<div class="section-body"><div class="inspector-list-title">Current Arranger Chain</div>)"
			R"(<div class="inspector-arranger-steps" contextmenu="inspector-arranger-step-menu"/>)"
			R"(<div class="inspector-list-title">Arranger Events</div>)"
			R"(<div class="inspector-arranger-events" contextmenu=""/>)"
			R"(<div class="inspector-row" row="arrangerJumpMode"><span class="inspector-label">Jump Mode</span>)"
			R"(<select control="arrangerJumpMode" title="Jump Mode"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" section="articulations" label="Articulation Map">)"
			R"(<button class="section-header">Articulation Map</button><div class="section-body">)"
			R"(<div class="inspector-row" row="articulationMap"><span class="inspector-label">Map</span>)"
			R"(<select control="articulationMap" title="Active Articulation Map"/></div>)"
			R"(<div class="inspector-buttons"><button class="inspector-articulation-setup")"
			R"( title="Articulation Map Setup">Setup...</button></div>)"
			R"(</div></div>)"
			// The track's versions (reference manual pp. 231-232, docs/features/track-versions.md), which the commands
			// change on every selected track.
			R"(<div class="inspector-section" section="trackVersions" label="Track Versions">)"
			R"(<button class="section-header">Track Versions</button><div class="section-body">)"
			R"(<div class="inspector-row" row="versionName"><span class="inspector-label">Name</span>)"
			R"(<textdisplay class="display" control="versionName" title="Track Version Name"/></div>)"
			R"(<div class="inspector-row" row="versionId"><span class="inspector-label">ID</span>)"
			R"(<span class="inspector-version-id"/><span class="inspector-version-indicator")"
			R"( title="More Than One Track Version">+</span></div>)"
			R"(<div class="inspector-versions"/>)"
			R"(<div class="inspector-buttons">)"
			R"(<button class="inspector-version-add" title="Add new Track Version">New</button>)"
			R"(<button class="inspector-version-duplicate" title="Duplicate active Track Version">Duplicate</button>)"
			R"(<button class="inspector-version-remove" title="Delete active Track Version">Delete</button>)"
			R"(</div>)"
			R"(</div></div>)"
			// The signature track's (reference manual pp. 183, 321, docs/features/signature-track.md): a row per time
			// signature event with its click pattern, which a double click opens the Click Pattern Editor on.
			R"(<div class="inspector-section" section="signature" label="Signature Track">)"
			R"(<button class="section-header">Signature Track</button><div class="section-body">)"
			R"(<div class="inspector-list-title">Time Signature Events</div>)"
			R"(<div class="inspector-signature-events"/>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" section="inserts" label="Inserts"/>)"
			R"(<div class="inspector-section" section="notepad" label="Notepad">)"
			R"(<button class="section-header">Notepad</button><div class="section-body">)"
			R"(<textarea class="notepad" rows="5"/></div></div>)"
			R"(</div>)";

		using widgets::Options;

		// The MIDI modifiers (pp. 1099-1102): their controls are named after the channel's modifiers in channel.set,
		// "modifiers-" then the key, separated by dashes, with the index of a pair and the field of a generator or
		// range.
		Options randomTargets()
		{
			return {{"off", "Off"}, {"position", "Position"}, {"pitch", "Pitch"}, {"velocity", "Velocity"},
				{"length", "Length"}};
		}

		Options rangeTargets()
		{
			return {{"off", "Off"}, {"velocityLimit", "Vel. Limit"}, {"velocityFilter", "Vel. Filter"},
				{"noteLimit", "Note Limit"}, {"noteFilter", "Note Filter"}};
		}

		// Random positions and lengths show in ticks of 480 to a quarter note, as the reference's do; the engine's
		// are finer.
		constexpr int64_t g_ticksPerShownTick = time::g_ticksPerQuarter / 480;

		std::string integerField(const std::string& control, int min, int max, int value, const char* title = "")
		{
			return R"(<valuefield control="modifiers-)" + control + R"(" min=")" + std::to_string(min) + R"(" max=")" +
				std::to_string(max) + R"(" default=")" + std::to_string(value) + R"(" step="1" decimals="0" title=")" +
				title + R"("/>)";
		}

		std::string row(const std::string& name, const std::string& label, const std::string& controls)
		{
			return R"(<div class="inspector-row" row=")" + name + R"("><span class="inspector-label">)" + label +
				"</span>" + controls + "</div>";
		}

		std::string modifiersRml()
		{
			std::string rml = R"(<button class="section-header">MIDI Modifiers</button><div class="section-body">)"
							  R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass")"
							  R"( control="modifiers-bypass" title="Bypass MIDI Modifiers">Bypass</button></div>)";
			rml += row("transpose", "Transpose", integerField("transpose", -127, 127, 0));
			rml += row("velocityShift", "Vel. Shift", integerField("velocityShift", -127, 127, 0));
			rml += row("velocityCompression", "Vel. Comp.",
				integerField("velocityCompression-0", 1, 16, 1, "Numerator") +
					integerField("velocityCompression-1", 1, 16, 1, "Denominator"));
			rml += row("lengthCompression", "Len. Comp.",
				integerField("lengthCompression-0", 1, 16, 1, "Numerator") +
					integerField("lengthCompression-1", 1, 16, 1, "Denominator"));
			for (const char* kind : {"random", "range"})
				for (int i = 0; i < 2; ++i)
				{
					const bool random = kind == std::string("random");
					const std::string name = std::string(kind) + "-" + std::to_string(i);
					const std::string label = std::string(random ? "Random " : "Range ") + std::to_string(i + 1);
					const int low = random ? -127 : 0; // ranges: velocities or pitches
					std::string select = R"(<select control="modifiers-)";
					select += name;
					select += R"(-target" title=")";
					select += label;
					select += R"( Target"/>)";
					rml += row(name, label, select);
					rml += row(name + "-values", "",
						integerField(name + "-minimum", low, 127, 0, "Minimum") +
							integerField(name + "-maximum", low, 127, random ? 0 : 127, "Maximum"));
				}
			return rml + "</div>";
		}

		std::string expressionLabel(size_t index)
		{
			const size_t firstController = plugin::expressionId(plugin::NoteExpression::MidiControlFirst);
			if (index >= firstController)
				return "CC " + std::to_string(index - firstController);
			if (index == plugin::expressionId(plugin::NoteExpression::MidiPitchBend))
				return "Pitchbend";
			if (index == plugin::expressionId(plugin::NoteExpression::MidiPolyPressure))
				return "Poly Pressure";
			std::string name = engine::g_pointExpressionNames.at(index);
			name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
			return name;
		}

		// The Note Expression section (pp. 1300-1302, #1513): its bypass, a row per expression with its visibility
		// (#2120) and its input's short name (the In column), of which a click selects one, that one's Parameter
		// Details: its Parameter Color (#2120), a color of the project's color set, its input (Input), MIDI Learn, and
		// its range (Max. Value and Min. Value), and the Global section's Show Additional Functions.
		std::string noteExpressionRml()
		{
			std::string rml = R"(<button class="section-header">Note Expression</button><div class="section-body">)"
							  R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass")"
							  R"( control="noteExpression-bypass" title="Bypass Note Expression">Bypass</button></div>)"
							  R"(<div class="inspector-expression-list">)";
			for (size_t i = 0; i < engine::g_pointExpressionNames.size(); ++i)
			{
				rml += R"(<div class="inspector-row list-item" expression=")" + std::to_string(i) +
					R"("><button type="toggle" class="toggle" control="noteExpression-visible" title="Visibility"/>)"
					R"(<span class="expression-in"/><span class="expression-name">)" +
					expressionLabel(i) + "</span></div>";
			}
			rml += R"(</div><div class="inspector-list-title">Parameter Details</div>)";
			rml += row("expressionColor", "Color",
				R"(<span class="color-swatch"/><select control="noteExpression-color" title="Parameter Color"/>)");
			rml += row("expressionInput", "Input", R"(<select control="noteExpression-input" title="Input"/>)");
			rml += R"(<div class="inspector-buttons"><button type="toggle" class="toggle text")"
				   R"( control="noteExpression-learn" title="MIDI Learn">Learn</button></div>)";
			for (const char* each : {"max", "min"})
			{
				const std::string end = each;
				const std::string label = end == "max" ? "Max" : "Min";
				std::string field = R"(<valuefield control="noteExpression-)";
				field += end;
				field += R"(" step="0.01" decimals="2" title=")";
				field += label;
				field += R"(. Value"/>)";
				rml += row("expression-" + end, label, field);
			}
			return rml +
				R"(<div class="inspector-list-title">Global</div><div class="inspector-buttons">)"
				R"(<button class="inspector-expression-functions" title="Show Additional Functions">)"
				R"(Functions</button></div></div>)";
		}

		// An expression's input as the In column shows it: PB, AT, PP or a controller's number (p. 1304).
		std::string inputShort(const std::string& input)
		{
			if (input == "pitchBend")
				return "PB";
			if (input == "aftertouch")
				return "AT";
			if (input == "polyPressure")
				return "PP";
			return input.rfind("cc", 0) == 0 ? input.substr(2) : "";
		}

		// The inputs Input offers: the controllers but those the MIDI Controller Setup hides (#2120, p. 1302), and the
		// input set.
		Options expressionInputs(const std::bitset<128>& hidden, const std::string& input)
		{
			Options options = {{"none", "Off"}, {"pitchBend", "Pitchbend"}, {"aftertouch", "Aftertouch"},
				{"polyPressure", "Poly Pressure"}};
			for (size_t number = 0; number < hidden.size(); ++number)
				if (const std::string value = "cc" + std::to_string(number); !hidden.test(number) || value == input)
					options.emplace_back(value, "CC " + std::to_string(number));
			return options;
		}

		// The input MIDI Learn takes from a message's bytes: a controller's, pitch bend or either pressure; else none.
		std::string learnedInput(const Json& bytes)
		{
			const int status = bytes.empty() ? 0 : bytes.at(0).get<int>() & 0xF0;
			if (status == 0xB0 && bytes.size() > 1)
				return "cc" + std::to_string(bytes.at(1).get<int>());
			if (status == 0xE0)
				return "pitchBend";
			if (status == 0xA0)
				return "polyPressure";
			return status == 0xD0 ? "aftertouch" : "";
		}

		// The Quick Controls section (pp. 1007-1010, #195): a row per slot with the parameter assigned to it (a
		// drop-down list of the track's parameters, No Parameter for an empty slot) and a place for its value, which
		// showQuickControls fills: a drop-down list for a stepped parameter with options, a value field for the others.
		std::string quickControlsRml()
		{
			// Read and Write for the assigned parameters' automation (p. 1007), and QC Learn Mode (p. 1009).
			std::string rml =
				R"(<button class="section-header">Quick Controls</button><div class="section-body">)"
				R"(<div class="inspector-buttons"><button type="toggle" class="toggle automation-read")"
				R"( control="quickControls-read" title="Read Automation">)"
				R"(<svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
				R"(<button type="toggle" class="toggle automation-write" control="quickControls-write")"
				R"( title="Write Automation"><svg class="icon" src="../icons/track-write-automation.svg"/>)"
				R"(</button><button type="toggle" class="toggle text" control="quickControls-learn")"
				R"( title="QC Learn Mode">Learn</button></div>)";
			for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
			{
				rml += R"(<div class="inspector-row quick-control" slot=")" + std::to_string(slot) +
					R"(">)"
					R"(<select control="quickControl-)" +
					std::to_string(slot) + R"(" title="Quick Control )" + std::to_string(slot + 1) +
					R"("/>)"
					R"(<div class="quick-control-value" slot=")" +
					std::to_string(slot) + R"("/></div>)";
			}
			return rml + "</div>";
		}

		// A plugin parameter's Add to Quick Controls, into the next empty slot, and Add to Quick Controls Slot, with a
		// submenu of the slots (p. 1009), on the insert slots' context menu; their labels name the parameter.
		std::string quickSlotsMenuRml()
		{
			std::string rml =
				R"(<menuitem class="insert-menu-add-qc"><span class="qc-label"/></menuitem>)"
				R"(<menuitem class="insert-menu-qc-slot" submenu="qc-slot"><span class="qc-label"/><menu>)";
			for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
				rml += R"(<menuitem qc-insert-slot=")" + std::to_string(slot) + R"(">Quick Control )" +
					std::to_string(slot + 1) + "</menuitem>";
			return rml + "</menu></menuitem>";
		}

		// The MIDI Inserts and MIDI Sends sections (pp. 1104-1106): their controls are named after the channel's
		// midiInserts and midiSends in channel.set, the section, then the slot's index and its field or "parameter-"
		// and a parameter's key ("midiInserts-0-effect", "midiSends-1-parameter-rate"), or the section's own field
		// ("midiInserts-bypass", "midiInserts-divider", "midiSends-pre"). Each slot has the control panel of its effect
		// below it, which its edit button opens and closes. The inserts have the divider between their slots too, a
		// line in a grip at each of its five places, shown at the one it is at, which is dragged to another (p. 1105).
		std::string midiEffectsRml(bool sends)
		{
			const std::string section = sends ? "midiSends" : "midiInserts";
			const std::string title = sends ? "MIDI Sends" : "MIDI Inserts";
			std::string rml = R"(<button class="section-header">)" + title + R"(</button><div class="section-body">)";
			rml += R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass" control=")" +
				section + R"(-bypass" title="Bypass )" + title + R"(">Bypass</button>)";
			if (sends)
				rml += R"(<button type="toggle" class="toggle text" control="midiSends-pre")"
					   R"( title="Pre/Post MIDI Modifiers and Inserts">Pre</button>)";
			rml += "</div>";
			if (!sends)
				rml += row("divider", "Divider",
					R"(<select control="midiInserts-divider" title="Divider: the inserts above it are recorded"/>)");
			const auto divider = [](size_t gap)
			{
				return R"(<div class="midi-divider" gap=")" + std::to_string(gap) +
					R"(" title="Divider: drag it to record the inserts above it"><div class="midi-divider-line"/></div>)";
			};
			for (size_t slot = 0; slot < 4; ++slot)
			{
				const std::string name = section + "-" + std::to_string(slot);
				if (!sends)
					rml += divider(slot);
				rml += R"(<div class="midi-effect-slot" slot=")";
				rml += std::to_string(slot);
				rml += R"("><div class="inspector-row"><button type="toggle" class="toggle" control=")";
				rml += name;
				rml += R"(-on" title="Activate">)";
				rml += std::to_string(slot + 1);
				rml += R"(</button><select control=")";
				rml += name;
				rml += R"(-effect" title="Select Effect Type"/><button class="midi-effect-edit" title="Open/Close )";
				rml += sends ? "Send" : "Insert";
				rml += R"( Effect Editor">e</button></div>)";
				if (sends)
					rml += row("output", "Output", R"(<select control=")" + name + R"(-output" title="Send Output"/>)");
				rml += R"(<div class="midi-effect-panel"/></div>)";
			}
			if (!sends)
				rml += divider(4);
			return rml + "</div>";
		}

		// A MIDI effect's control panel: a drop-down list for a parameter with options, a value field for the others.
		std::string midiEffectPanelRml(const std::string& slot, const Json& effect)
		{
			std::string rml;
			for (const Json& parameter : effect.at("parameters"))
			{
				const std::string key = parameter.at("key").get<std::string>();
				const std::string label = Rml::StringUtilities::EncodeRml(parameter.at("name").get<std::string>());
				std::string control = slot;
				control += "-parameter-";
				control += key;
				std::string field;
				if (!parameter.at("options").empty())
				{
					field = R"(<select control=")";
					field += control;
					field += R"(" title=")";
					field += label;
					field += R"("/>)";
					rml += row(key, label, field);
					continue;
				}
				const bool stepped = parameter.at("stepped").get<bool>();
				field = R"(<valuefield control=")";
				field += control;
				for (const auto& [attribute, value] : {std::pair{"min", parameter.at("minimum")},
						 std::pair{"max", parameter.at("maximum")}, std::pair{"default", parameter.at("default")}})
				{
					field += R"(" )";
					field += attribute;
					field += R"(=")";
					field += widgets::format(value.get<float>());
				}
				field += stepped ? R"(" step="1" decimals="0)" : R"(" step="0.5" decimals="1)";
				field += R"(" unit=")";
				field += Rml::StringUtilities::EncodeRml(parameter.at("unit").get<std::string>());
				field += R"(" title=")";
				field += label;
				field += R"("/>)";
				rml += row(key, label, field);
			}
			return rml;
		}

		// A MIDI effect control's name split at its dashes: section, slot, field and, for a parameter, its key.
		std::vector<std::string> midiEffectPath(const std::string& control)
		{
			std::vector<std::string> path;
			size_t from = 0;
			while (from <= control.size() && path.size() < 3)
			{
				const size_t dash = std::min(control.find('-', from), control.size());
				path.push_back(control.substr(from, dash - from));
				from = dash + 1;
			}
			if (from <= control.size())
				path.push_back(control.substr(from));
			return path;
		}

		// The Inserts section (pp. 541-548, #113): one row per slot, whose controls are named after the slot's index
		// in channel.slots, "inserts-" then the index and the field ("inserts-0-bypass", "inserts-2-active",
		// "inserts-1-parameter-3"). A slot's name opens the effect selector when the slot is empty, else its control
		// panel; its edit button opens and closes the panel too; the slot's context menu selects or removes. A loaded
		// slot's split row (#638) has the switch that routes its stereo output to two mono tracks, one per side, and
		// the two destination lists ("inserts-0-split", "inserts-0-split-left", "inserts-0-split-right").
		std::string insertsRml()
		{
			std::string rml = R"(<button class="section-header">Inserts</button><div class="section-body">)";
			for (size_t slot = 0; slot < engine::g_maxSlots; ++slot)
			{
				const std::string name = "inserts-" + std::to_string(slot);
				rml += R"(<div class="insert" slot=")";
				rml += std::to_string(slot);
				rml += R"(" contextmenu="inspector-insert-menu"><div class="inspector-row">)"
					   R"(<button type="toggle" class="toggle insert-bypass" control=")";
				rml += name;
				rml += R"(-bypass" title="Bypass Effect">B</button>)"
					   R"(<button class="insert-name" title="Select Effect, or open the Effect Control Panel"/>)"
					   R"(<button type="toggle" class="toggle insert-active" control=")";
				rml += name;
				rml += R"(-active" title="Activate Effect">A</button>)"
					   R"(<button class="insert-edit" title="Open/Close Effect Control Panel">e</button></div>)"
					   R"(<div class="insert-split"><div class="inspector-row">)"
					   R"(<button type="toggle" class="toggle text insert-split-on" control=")";
				rml += name;
				rml += R"(-split" title="Split the slot's Stereo Output to Two Mono Tracks">Split</button>)"
					   R"(<span class="inspector-label">L</span><select control=")";
				rml += name;
				rml += R"(-split-left" title="Left Side's Mono Track"/>)"
					   R"(<span class="inspector-label">R</span><select control=")";
				rml += name;
				rml += R"(-split-right" title="Right Side's Mono Track"/></div></div>)"
					   R"(<div class="insert-panel"/></div>)";
			}
			return rml + "</div>";
		}

		// A slot's control panel (p. 563): a drop-down list for a parameter with options, a value field for the
		// others, named "inserts-<slot>-parameter-<id>".
		std::string insertPanelRml(const std::string& slot, const Json& plugin)
		{
			std::string rml;
			for (const Json& parameter : plugin.at("parameters"))
			{
				const std::string id = parameter.at("id").dump();
				const std::string label = Rml::StringUtilities::EncodeRml(parameter.at("name").get<std::string>());
				std::string control = slot;
				control += "-parameter-";
				control += id;
				std::string field;
				if (!parameter.at("options").empty())
				{
					field = R"(<select control=")";
					field += control;
					field += R"(" title=")";
					field += label;
					field += R"("/>)";
					rml += row(id, label, field);
					continue;
				}
				const bool stepped = parameter.at("stepped").get<bool>();
				field = R"(<valuefield control=")";
				field += control;
				field += R"(" min=")";
				field += widgets::format(parameter.at("minimum").get<float>());
				field += R"(" max=")";
				field += widgets::format(parameter.at("maximum").get<float>());
				field += R"(" default=")";
				field += widgets::format(parameter.at("default").get<float>());
				field += stepped ? R"(" step="1" decimals="0)" : R"(" step="0.5" decimals="1)";
				field += R"(" unit=")";
				field += Rml::StringUtilities::EncodeRml(parameter.at("unit").get<std::string>());
				field += R"(" title=")";
				field += label;
				field += R"("/>)";
				rml += row(id, label, field);
			}
			return rml;
		}

		// The built-in effect a plugin id names, in processor.list's answer: nullptr for another format or an
		// instrument.
		const Json* builtinEffect(const Json& processors, const std::string& plugin)
		{
			const std::string prefix = "builtin:";
			if (plugin.compare(0, prefix.size(), prefix) != 0)
				return nullptr;
			const auto found = std::find_if(processors.begin(), processors.end(), [&](const Json& each)
				{ return each.at("id") == plugin.substr(prefix.size()) && each.at("instrument") == false; });
			return found != processors.end() ? &*found : nullptr;
		}

		// The mono tracks a slot's split output may be routed to (#638): every track whose channel is mono with
		// audio, except the slot's own channel and the ones whose audio comes back to it (routesTo), which would
		// close a loop. The engine refuses the rest.
		widgets::Options splitDestinations(const Json& project, uint64_t own)
		{
			widgets::Options options;
			const Json channels = project.value("channels", Json::array());
			for (const Json& track : project.at("tracks"))
			{
				if (track.at("channel") == 0)
					continue;
				const uint64_t id = track.at("channel").get<uint64_t>();
				if (id == own)
					continue;
				const auto channel = std::find_if(
					channels.begin(), channels.end(), [id](const Json& each) { return each.at("id") == id; });
				if (channel == channels.end() || channel->at("format") != "mono")
					continue;
				if (!routesTo(project, id, own))
					options.emplace_back(std::to_string(id), track.at("name").get<std::string>());
			}
			return options;
		}

		bool showsTicks(const Json& random)
		{
			return random.at("target") == "position" || random.at("target") == "length";
		}

		// A modifier control's name after "modifiers-": the key, then the index of a pair and a generator's or range's
		// field.
		std::vector<std::string> modifierPath(const std::string& control)
		{
			std::vector<std::string> path;
			size_t from = std::string("modifiers-").size();
			while (from <= control.size())
			{
				const size_t dash = std::min(control.find('-', from), control.size());
				path.push_back(control.substr(from, dash - from));
				from = dash + 1;
			}
			return path;
		}

		void setAttribute(Rml::Element& element, const char* name, const std::string& value)
		{
			if (element.GetAttribute<Rml::String>(name, "") != value)
				element.SetAttribute(name, value);
		}

		// A toggle button's state.
		void checked(Rml::Element& button, bool on)
		{
			if (on)
				button.SetAttribute("checked", "");
			else
				button.RemoveAttribute("checked");
		}

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		// The object with that id in a list of the project, or null.
		const Json* findIn(const Json* project, const char* list, const Json& id)
		{
			if (project == nullptr || !project->is_object())
				return nullptr;
			for (const Json& object : project->at(list))
				if (object.at("id") == id)
					return &object;
			return nullptr;
		}

		// Whether tracks of a type have versions (docs/features/track-versions.md).
		bool hasVersions(const std::string& type)
		{
			return type == "audio" || type == "instrument" || type == "midi";
		}

		// A channel's input transformer mode: off, project or track.
		std::string inputTransformerMode(const Json& channel)
		{
			if (!channel.is_object())
				return "off";
			const Json transformer = channel.value("inputTransformer", Json::object());
			return transformer.value("mode", std::string("off"));
		}

		// What a field's gesture changes, as EngineBinding::sendStep names it: the inspector's step owner, then e.g.
		// "channel 5 volume". The mixers have owners of their own, so they follow its steps (#716).
		std::string stepKey(const std::string& owner, const Json& channel, const std::string& name)
		{
			return owner + "channel " + channel.dump() + " " + name;
		}

		// A bar number as the Signature Track Inspector shows it, from 1; nothing for text that isn't one.
		std::optional<int64_t> parseBarNumber(const std::string& text)
		{
			const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
			const auto first = std::find_if_not(text.begin(), text.end(), space);
			const auto last = std::find_if_not(text.rbegin(), text.rend(), space).base();
			if (first == text.end() || first >= last)
				return std::nullopt;
			const char* const begin = text.data() + (first - text.begin());
			const char* const end = text.data() + (last - text.begin());
			int64_t value = 0;
			const auto [parsed, error] = std::from_chars(begin, end, value);
			if (error != std::errc() || parsed != end || value < 1)
				return std::nullopt;
			return value;
		}
	}

	Inspector::Inspector(EngineBinding& binding, Rml::Element& root, std::function<void(uint64_t track)> editChannel,
		std::function<void(uint64_t track)> setupArticulations,
		std::function<void(uint64_t track, bool project)> openInputTransformer, std::function<void()> openArranger)
		: m_binding(binding), m_stepOwner(binding.stepOwner("inspector")), m_root(root.GetObserverPtr()),
		  m_arrangerDrop(g_arrangerDrop), m_editChannel(std::move(editChannel)),
		  m_setupArticulations(std::move(setupArticulations)), m_openInputTransformer(std::move(openInputTransformer)),
		  m_openArranger(std::move(openArranger)),
		  // Another project replaces the edits in progress: the ids they were for may be the new project's too.
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  dropEdits();
				  // The in-place editors closed without an editor.changed, and the new project's ids start again.
				  m_inPlace.clear();
				  m_openPanels.clear();
				  m_sendChannel = 0;
				  readInPlace();
			  })),
		  m_devicesChanged(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  readColorSettings(values);
				  if (const auto level = values.find("audio.defaultSendLevel"); level != values.end())
				  {
					  m_defaultSendLevel = level->get<double>();
					  m_sendLevelKnown = true;
					  m_stale = true;
				  }
				  if (const auto devices = values.find("midi.devices"); devices != values.end())
				  {
					  m_devices = *devices;
					  m_devicesKnown = true;
					  m_stale = true;
				  }
				  if (const auto hidden = values.find("ui.hiddenControllers"); hidden != values.end())
				  {
					  hideControllers(*hidden);
					  m_hiddenKnown = true;
				  }
				  if (const auto favorites = values.find("ui.effectFavorites"); favorites != values.end())
				  {
					  // An event from before the last change we sent ourselves: our own answer brings the value.
					  if (m_effectFavoritesSent && *favorites != *m_effectFavoritesSent)
						  return;
					  m_effectFavoritesSent.reset();
					  m_effectFavorites = *favorites;
					  m_favoritesKnown = true;
					  m_stale = true; // a favorite shows in the selector when it next opens
				  }
			  })),
		  // Hidden and collection changes turn processor.list's offered flags off and on: the selector follows.
		  m_pluginsChanged(binding.on("plugins.changed", [this](const engine::Event&) { readProcessors(); })),
		  m_inPlaceChanged(binding.on("editor.changed",
			  [this](const engine::Event& event)
			  {
				  const std::string editor = event.data.at("editor").get<std::string>();
				  const std::string prefix = "inPlace:";
				  if (editor.rfind(prefix, 0) != 0)
					  return;
				  const uint64_t track = std::stoull(editor.substr(prefix.size()));
				  if (event.data.at("open").get<bool>())
					  m_inPlace.insert(track);
				  else
					  m_inPlace.erase(track);
				  m_stale = true;
			  })),
		  // An undo or redo brings back or removes tracks with their open in-place editors, without an editor.changed;
		  // a step that changed only channels or a bus's volume changes none (#1881).
		  m_historyChanged(binding.on("history.changed",
			  [this](const engine::Event& changed)
			  {
				  if (!changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					  readInPlace();
			  })),
		  // The Arranger Track section follows arranger.changed, as arranger.setMode brings no project read; turning
		  // arranger mode off announces no transport.changed, so it reads the transport again, as the track list does.
		  m_arrangerChanged(binding.on("arranger.changed",
			  [this](const engine::Event& event)
			  {
				  m_arranger = event.data;
				  m_arrangerHanded = m_binding.handed();
				  m_stale = true;
				  readArrangerPlaying();
			  })),
		  m_transportChanged(
			  binding.on("transport.changed", [this](const engine::Event& event) { followArranger(event.data); })),
		  // MIDI Learn assigns the next controller, pitch bend or aftertouch the track receives (p. 1304): from the
		  // MIDI inputs among all MIDI inputs while its MIDI input is All MIDI Inputs, from its port while that is a
		  // single port (#641), else none.
		  m_activity(binding.on("midi.activity",
			  [this](const engine::Event& event)
			  {
				  if (!m_learning)
					  return;
				  const std::string from = m_channel.value("midiInput", std::string("all"));
				  const auto received = [&](const Json& message)
				  {
					  const std::string backend = message.value("backend", std::string());
					  const std::string id = message.value("id", std::string());
					  return from == "all" ? m_notInAllInputs.count(backend + " " + id) == 0
										   : from == backend + "/in/" + id;
				  };
				  for (const Json& message : event.data.at("received"))
					  if (const std::string input = learnedInput(message.at("bytes"));
						  m_learning && !input.empty() && received(message))
					  {
						  learn(false);
						  sendExpressionInput({{"input", input}});
					  }
			  })),
		  m_portsChanged(binding.on("midi.changed", [this](const engine::Event& event) { readPorts(event.data); })),
		  m_quickPresetsChanged(
			  binding.on("quickControl.presetsChanged", [this](const engine::Event&) { readQuickPresets(); })),
		  m_quickTouchedEvent(binding.on("automation.touched",
			  [this](const engine::Event& event)
			  {
				  const Json& touched = event.data.at("touched");
				  learnQuickControl(touched.empty() ? Json() : touched.at(0));
			  })),
		  // The signature track's click patterns change without an undo step.
		  m_metronomeChanged(binding.on("metronome.changed",
			  [this](const engine::Event& event)
			  {
				  m_metronomeEvent = event.data;
				  m_metronomeHanded = m_binding.handed();
				  m_stale = true;
			  }))
	{
		root.SetClass("inspector", true);
		// A refused pattern edit, such as while the signature track is locked, shows the event's pattern again.
		m_clickEditor.onRefusal([this] { m_stale = true; });
		// Set up Sections from an empty area (p. 167), in the project window's document; the controls have none.
		root.SetAttribute("contextmenu", "inspector-setup");
		root.SetInnerRML(g_rml);
		if (Rml::Element* section = root.QuerySelector("[section=sends]"))
		{
			std::string rml = R"(<button class="section-header">Sends</button><div class="section-body">)";
			for (int number = 1; number <= 8; ++number)
			{
				const std::string prefix = "send-" + std::to_string(number) + "-";
				rml.append(R"(<div class="audio-send" send=")").append(std::to_string(number));
				rml.append(
					   R"(" contextmenu="inspector-send-menu"><div class="inspector-row"><span class="inspector-label">)")
					.append(std::to_string(number));
				rml.append(R"(</span><select control=")").append(prefix);
				rml += R"(destination" title="Send Destination"/></div><div class="inspector-row">)";
				rml.append(R"(<button type="toggle" class="toggle text" control=")")
					.append(prefix)
					.append(R"(on">On</button>)");
				rml.append(R"(<button type="toggle" class="toggle text" control=")").append(prefix);
				rml.append(R"(preFader" title="Pre-/Post-Fader">Pre</button><valuefield control=")").append(prefix);
				rml += R"(level" min="-144" max="6" default="0" step="0.5" decimals="1" unit="dB"/>)"
					   R"(</div></div>)";
			}
			section->SetInnerRML(rml + "</div>");
		}
		if (Rml::Element* modifiers = root.QuerySelector("[section=modifiers]"))
			modifiers->SetInnerRML(modifiersRml());
		for (const bool sends : {false, true})
			if (Rml::Element* section = root.QuerySelector(sends ? "[section=midiSends]" : "[section=midiInserts]"))
				section->SetInnerRML(midiEffectsRml(sends));
		if (Rml::Element* section = root.QuerySelector("[section=noteExpression]"))
			section->SetInnerRML(noteExpressionRml());
		if (Rml::Element* section = root.QuerySelector("[section=inserts]"))
			section->SetInnerRML(insertsRml());
		if (Rml::Element* section = root.QuerySelector("[section=quickControls]"))
			section->SetInnerRML(quickControlsRml());
		Rml::ElementList controls;
		root.QuerySelectorAll(controls, "[control], textarea");
		for (Rml::Element* control : controls)
			control->SetAttribute("contextmenu", "");
		// The insert slots' controls open the slot's context menu instead, also within its control panel.
		root.QuerySelectorAll(controls, "[section=inserts] [control]");
		for (Rml::Element* control : controls)
			control->SetAttribute("contextmenu", "inspector-insert-menu");
		root.QuerySelectorAll(controls, "[section=sends] [control]");
		for (Rml::Element* control : controls)
			control->SetAttribute("contextmenu", "inspector-send-menu");
		// The Current Arranger Chain list's context menu (p. 409) and the Retrospective Recording pop-up menu
		// (pp. 354-356), in the body, so that no container clips them.
		if (Rml::ElementDocument* document = root.GetOwnerDocument())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(
				R"(<menu id="inspector-arranger-step-menu">)"
				R"(<menuitem class="arranger-remove-touched">Remove Touched</menuitem>)"
				R"(<menuitem class="arranger-remove-selected">Remove Selected</menuitem></menu>)"
				R"(<menu id="inspector-retrospective-menu">)"
				R"(<menuitem class="retrospective-linear">Insert as Linear Recording</menuitem>)"
				R"(<menuitem class="retrospective-cycle">Insert as Cycle Recording</menuitem>)"
				R"(<menuitem class="retrospective-empty">Empty Retrospective Record Buffer</menuitem></menu>)"
				R"(<menu id="inspector-expression-menu">)"
				R"(<menuitem type="toggle" class="expression-used">Show only used Expressions</menuitem>)"
				R"(<menuitem class="expression-all-visible">Make all Expressions visible</menuitem>)"
				R"(<menuitem class="expression-only-edited">Make only edited Expression visible</menuitem>)"
				R"(<menuitem class="expression-load-inputs">Load Input Assignment...</menuitem>)"
				R"(<menuitem class="expression-save-inputs">Save Input Assignment...</menuitem>)"
				R"(<menuitem class="expression-controller-setup")"
				R"( onclick="gnubase.ui.command{command = 'midi.controllerSetup'}">MIDI Controller Setup</menuitem>)"
				R"(</menu>)"
				// The insert slots' effect selector (pp. 544, 563, #113), filled when it opens, with its search
				// field on top; and a slot's context menu.
				R"(<menu id="inspector-effect-menu">)"
				R"(<input type="text" class="insert-search" placeholder="Search"/></menu>)"
				R"(<menu id="inspector-insert-menu">)"
				R"(<menuitem class="insert-menu-select">Select Effect...</menuitem>)"
				R"(<menuitem class="insert-menu-remove">Remove Insert</menuitem>)" +
				quickSlotsMenuRml() +
				R"(</menu>)"
				R"(<menu id="inspector-quickcontrols-menu">)"
				R"(<menuitem submenu="presets">Presets<menu class="quickcontrols-presets"/></menuitem>)"
				R"(<menuitem class="quickcontrols-show-automated">Show Automated QC Assignments</menuitem>)"
				R"(<menuitem class="quickcontrols-defaults">Get Default QCs from Plug-in</menuitem>)"
				R"(<menuitem class="quickcontrols-remove-all">Remove All QC Assignments</menuitem>)"
				R"(</menu><menu id="inspector-quickcontrols-targets"/><menu id="inspector-send-menu">)"
				R"(<menuitem class="send-pre">Move to Pre-Fader</menuitem>)"
				R"(<menuitem class="send-add-effect">Add Effect Track to Send...</menuitem></menu>)");
			for (Rml::ObserverPtr<Rml::Element>* kept : {&m_stepMenu, &m_retrospectiveMenu, &m_expressionMenu,
					 &m_effectMenu, &m_insertMenu, &m_quickMenu, &m_quickTargetMenu, &m_sendMenu})
			{
				Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				menu->AddEventListener(Rml::EventId::Click, this);
				menu->AddEventListener(Rml::EventId::Change, this);
				*kept = menu->GetObserverPtr();
			}
		}
		root.AddEventListener(Rml::EventId::Click, this);
		root.AddEventListener(Rml::EventId::Click, this, true); // a Ctrl+click on a quick control slot, before its list
		root.AddEventListener(Rml::EventId::Mousedown, this);   // for click and hold on S
		root.AddEventListener(Rml::EventId::Mousemove, this);   // the pointer over a step of the Arranger Chain list
		root.AddEventListener(Rml::EventId::Change, this);
		root.AddEventListener(Rml::EventId::Dblclick, this, true); // before a step name's own (showArranger)
		root.AddEventListener(Rml::EventId::Blur, this, true);     // blur doesn't bubble
		root.AddEventListener(Rml::EventId::Keydown, this, true);  // Escape leaves the notepad
		root.AddEventListener(m_arrangerDrop, this);               // arranger events dragged from the lane
		for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag, Rml::EventId::Dragend})
			root.AddEventListener(id, this); // the MIDI inserts' divider
		// The keys going down and up anywhere in the window, which the document hears wherever the focus is: they
		// change the pointer while the mouse rests (#1857).
		if (Rml::ElementDocument* document = root.GetOwnerDocument(); document != nullptr)
		{
			document->AddEventListener(Rml::EventId::Keydown, this);
			document->AddEventListener(Rml::EventId::Keyup, this);
			m_keyDocument = document->GetObserverPtr();
		}

		readInPlace(); // the in-place editors open already (reference manual p. 1259)
		m_binding.send("settings.get", {{"key", "audio.defaultSendLevel"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_sendLevelKnown)
				{
					m_defaultSendLevel = result.value.at("value").get<double>();
					m_stale = true;
				}
			});
		readArrangerPlaying();
		readQuickPresets();
		// The MIDI devices are a user setting (reference manual p. 1109); the next update shows them.
		m_binding.send("settings.get", {{"key", "midi.devices"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_devicesKnown) // gone, or newer changes win
					return;
				m_devices = result.value.at("value");
				m_stale = true;
			});
		// And the controllers the MIDI Controller Setup hides (#2120, p. 1302), which Input doesn't offer.
		m_binding.send("settings.get", {{"key", "ui.hiddenControllers"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_hiddenKnown)
					hideControllers(result.value.at("value"));
			});
		// The MIDI effects the slots offer, with their parameters (midiEffect.list).
		m_binding.send("midiEffect.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_midiEffects = result.value.at("effects");
				m_stale = true;
			});
		// The effects the insert slots' selector offers, with their parameters (processor.list), and the favorites
		// the user setting ui.effectFavorites marks.
		readProcessors();
		m_binding.send("settings.get", {{"key", "ui.effectFavorites"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_favoritesKnown) // gone, or newer changes win
					return;
				m_effectFavorites = result.value.at("value");
			});
		for (const char* key : {"ui.colorizeTracks", "ui.colorizeFolderTracks", "ui.colorStrength"})
			m_binding.send("settings.get", {{"key", key}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						readColorSettings(Json{{result.value.at("key").get<std::string>(), result.value.at("value")}});
				});
		show();
	}

	void Inspector::readColorSettings(const Json& values)
	{
		for (const auto& [key, flag] : {std::pair{"ui.colorizeTracks", &m_colorizeTracks},
				 std::pair{"ui.colorizeFolderTracks", &m_colorizeFolders}})
			if (const auto value = values.find(key); value != values.end() && value->is_boolean())
			{
				*flag = value->get<bool>();
				m_stale = true;
			}
		if (const auto value = values.find("ui.colorStrength"); value != values.end() && value->is_number_integer())
		{
			m_colorStrength = value->get<int64_t>();
			m_stale = true;
		}
	}

	void Inspector::showSends()
	{
		const uint64_t id = m_channel.at("id").get<uint64_t>();
		std::set<uint64_t> parents;
		for (const Json& track : m_project->at("tracks"))
			if ((track.at("type") == "group" || track.at("type") == "effect" || track.at("type") == "folder") &&
				track.at("channel") != 0)
				parents.insert(track.at("channel").get<uint64_t>());
		std::set<uint64_t> targets = parents;
		for (const Json& bus : m_project->at("busses"))
			if (parents.count(bus.at("parent").get<uint64_t>()) != 0)
				targets.insert(bus.at("id").get<uint64_t>());
		widgets::Options destinations{{"0", "No Destination"}};
		for (const auto& choice : outputChoices(*m_project, "audio", id))
			if (targets.count(std::stoull(choice.first)) != 0)
				destinations.push_back(choice);
		if (m_addEffectTrack)
			destinations.emplace_back("add", "Add Effect Track to Send");
		for (int number = 1; number <= 8; ++number)
		{
			const Json& send = m_channel.at("sends").at(number - 1);
			for (const std::string field : {"destination", "on", "preFader", "level"})
			{
				const std::string name = "send-" + std::to_string(number) + "-" + field;
				Rml::Element* control = m_root->QuerySelector("[control=" + name + "]");
				if (control == nullptr)
					continue;
				std::string value;
				if (field == "destination")
					value = std::to_string(send.at(field).get<uint64_t>());
				else if (field == "level")
					value = widgets::format(send.at(field).get<float>());
				else
					value = send.at(field).get<bool>() ? "1" : "0";
				value = fieldValue(stepKey(m_stepOwner, id, name), std::move(value));
				if (field == "destination")
				{
					widgets::fill(*control, destinations, value);
				}
				else if (field == "level")
				{
					control->SetAttribute("max", widgets::format(m_project->value("maxVolume", 6.0F)));
					control->SetAttribute("default",
						widgets::format(
							static_cast<float>(std::min(m_defaultSendLevel, m_project->value("maxVolume", 6.0)))));
					control->SetAttribute("value", value);
				}
				else
				{
					checked(*control, value == "1");
				}
			}
		}
	}

	void Inspector::setSend(uint64_t channel, int number, const std::string& field, const Json& value, int gesture)
	{
		std::string shown;
		if (field == "destination")
			shown = std::to_string(value.get<uint64_t>());
		else if (field == "level")
			shown = widgets::format(value.get<float>());
		else
			shown = value.get<bool>() ? "1" : "0";
		const Json step = {{"command", "channel.set"},
			{"parameters", {{"channel", channel}, {"sends", {{{"send", number}, {field, value}}}}}}};
		sendControlStep(gesture, stepKey(m_stepOwner, channel, "send-" + std::to_string(number) + "-" + field), shown,
			"Change Send", Json::array({step}));
	}

	void Inspector::changeSend(Rml::Element& control, const Rml::Event& event)
	{
		const Rml::Element* row = control.Closest(".audio-send");
		if (row == nullptr || !m_channel.is_object())
			return;
		const int number = row->GetAttribute<int>("send", 0);
		if (number < 1 || number > 8)
			return;
		const auto name = control.GetAttribute<Rml::String>("control", "");
		const std::string field = name.substr(name.find_last_of('-') + 1);
		Json value;
		if (field == "destination")
		{
			const auto selected = event.GetParameter<Rml::String>("value", "0");
			if (selected == "add")
			{
				if (m_addEffectTrack)
					m_addEffectTrack(control, m_selected, number);
				m_stale = true;
				return;
			}
			value = std::stoull(selected);
		}
		else if (field == "level")
		{
			value = event.GetParameter<float>("value", 0.0F);
		}
		else
		{
			value = event.GetParameter<bool>("value", false);
		}
		setSend(m_channel.at("id").get<uint64_t>(), number, field, value, event.GetParameter<int>("gesture", 0));
	}

	Inspector::~Inspector()
	{
		// Nothing is saved or renamed any more: the preset dialog goes too.
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_quickPresetDialog.get()))
		{
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		// MIDI Learn stops listening with the inspector. Sending may throw, which a destructor must not pass on.
		try
		{
			learn(false);
		}
		catch (const std::exception& error)
		{
			logging::warning("The inspector cannot stop listening for MIDI input: {}", error.what());
		}
		for (Rml::Element* menu : {m_stepMenu.get(), m_retrospectiveMenu.get(), m_expressionMenu.get(),
				 m_effectMenu.get(), m_insertMenu.get(), m_quickMenu.get(), m_quickTargetMenu.get(), m_sendMenu.get()})
			if (menu != nullptr)
			{
				menu->RemoveEventListener(Rml::EventId::Click, this);
				menu->RemoveEventListener(Rml::EventId::Change, this);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu);
			}
		if (!m_root)
			return;
		m_root->RemoveEventListener(Rml::EventId::Click, this);
		m_root->RemoveEventListener(Rml::EventId::Click, this, true);
		m_root->RemoveEventListener(Rml::EventId::Mousedown, this);
		m_root->RemoveEventListener(Rml::EventId::Mousemove, this);
		m_root->RemoveEventListener(Rml::EventId::Change, this);
		m_root->RemoveEventListener(Rml::EventId::Dblclick, this, true);
		m_root->RemoveEventListener(Rml::EventId::Blur, this, true);
		m_root->RemoveEventListener(Rml::EventId::Keydown, this, true);
		m_root->RemoveEventListener(m_arrangerDrop, this);
		for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag, Rml::EventId::Dragend})
			m_root->RemoveEventListener(id, this);
		if (Rml::ElementDocument* document = m_root->GetOwnerDocument())
			document->RemoveEventListener(Rml::EventId::Mouseup, this);
		if (Rml::Element* document = m_keyDocument.get())
		{
			document->RemoveEventListener(Rml::EventId::Keydown, this);
			document->RemoveEventListener(Rml::EventId::Keyup, this);
		}
	}

	void Inspector::update(const std::vector<uint64_t>& tracks, const Json& project, uint64_t loads, uint64_t read)
	{
		m_project = &project;
		m_read = read;
		if (tracks == m_selected && loads == m_loads && !m_stale)
			return;
		m_stale = false;
		const uint64_t track = tracks.empty() ? 0 : tracks.front();
		// An edit belongs to the track it started on: leaving the field takes it there before another track shows.
		Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		if (Rml::Element* focus = context != nullptr ? context->GetFocusElement() : nullptr;
			track != m_track && focus != nullptr && focus != m_root.get() && m_root->Contains(focus))
			focus->Blur();
		// MIDI Learn belongs to the track it started on.
		if (track != m_track)
		{
			learn(false);
			m_openPanels.clear(); // another channel's slots have other ids
		}
		m_track = track;
		m_selected = tracks;
		m_loads = loads;
		// The Quick Controls section's slots (quickControl.list) and the parameters its slots can be assigned
		// (parameter.list of the track's channel): asked when the track shown or the project read changes, so that
		// another client's changes show too. The slots shown stay until the new answer arrives.
		if (m_track != m_quickTrack)
		{
			m_quickTrack = m_track;
			m_quickLearnSlot = -1;
			m_quickLearned = Json();
			m_quickControls = Json::array();
			m_quickParameters = Json::array();
			m_quickLoads = 0;
		}
		if (loads != m_quickLoads)
		{
			m_quickLoads = loads;
			if (const Json* shown = m_project != nullptr ? findIn(m_project, "tracks", m_track) : nullptr;
				shown != nullptr && shown->value("channel", uint64_t{0}) != 0)
			{
				const uint64_t asked = m_track;
				const Json channel = shown->at("channel");
				m_binding.sendQuietly("quickControl.list", {{"track", asked}},
					[this, alive = std::weak_ptr<bool>(m_alive), asked](const engine::Result& result)
					{
						if (alive.expired() || !result.ok() || m_quickTrack != asked)
							return;
						if (m_quickControls != result.value.at("quickControls"))
						{
							m_quickControls = result.value.at("quickControls");
							m_stale = true;
						}
					});
				m_binding.sendQuietly("parameter.list", {{"channel", channel}},
					[this, alive = std::weak_ptr<bool>(m_alive), asked](const engine::Result& result)
					{
						if (alive.expired() || !result.ok() || m_quickTrack != asked)
							return;
						if (m_quickParameters != result.value.at("parameters"))
						{
							m_quickParameters = result.value.at("parameters");
							m_stale = true;
						}
					});
			}
		}
		show();
	}

	void Inspector::dropEdits()
	{
		Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		Rml::Element* focus = context != nullptr ? context->GetFocusElement() : nullptr;
		if (focus == nullptr || focus == m_root.get() || !m_root->Contains(focus))
			return;
		m_dropping = true;
		focus->Blur();
		m_dropping = false;
		m_stale = true; // the fields show the channel's values again
	}

	void Inspector::showArranger()
	{
		// The last arranger.changed, unless the project read is newer.
		const Json arranger = m_arranger.is_object() && m_read < m_arrangerHanded
			? m_arranger
			: m_project->value("arranger", Json::object());
		Json steps = Json::array();
		for (const Json& chain : arranger.value("chains", Json::array()))
			if (chain.at("id") == arranger.value("chain", Json()))
				steps = chain.at("steps");
		// arranger.goToStep and arranger.trigger need arranger mode and a chain with steps.
		const std::string off = arranger.value("mode", false) && !steps.empty() ? "" : R"( disabled="")";
		std::map<std::string, std::string> names; // by event id
		std::string events;
		for (const Json& event : arranger.value("events", Json::array()))
		{
			const std::string id = std::to_string(event.at("id").get<uint64_t>());
			const std::string& name = names[id] = Rml::StringUtilities::EncodeRml(event.at("name").get<std::string>());
			events.append(R"(<div class="arranger-row" event=")").append(id);
			events.append(R"("><button class="arranger-trigger" title="Trigger")").append(off);
			events.append(R"(>&gt;</button><span class="name">)").append(name).append("</span></div>");
		}
		std::string chain;
		for (size_t index = 0; index < steps.size(); ++index)
		{
			const std::string id = std::to_string(steps[index].at("event").get<uint64_t>());
			chain.append(R"(<div class="arranger-row" step=")").append(std::to_string(index));
			chain.append(R"("><button class="arranger-locate" title="Go to Step")").append(off);
			chain.append(R"(>&gt;</button><textdisplay class="name" control="arrangerEventName" event=")").append(id);
			chain.append(R"(" value=")").append(names[id]).append(R"(" disabled=""/>)");
			// Its repeats, which a double click types (p. 409), and its repeat mode (p. 407).
			chain.append(R"(<textdisplay class="repeats" control="arrangerRepeats" title="Repeats" value=")");
			chain.append(std::to_string(steps[index].at("repeats").get<int>()));
			chain.append(R"("/><select class="mode" control="arrangerMode" title="Repeat Mode">)");
			for (const auto& [mode, label] : g_arrangerModes)
				chain.append(R"(<option value=")")
					.append(mode)
					.append(steps[index].at("mode") == mode ? R"(" selected="">)" : R"(">)")
					.append(label)
					.append("</option>");
			chain.append("</select></div>");
		}
		Json shown = {{"chain", arranger.value("chain", Json())}, {"steps", steps}};
		if (shown != m_arrangerChain)
		{
			m_selectedSteps.clear(); // the indices would name other steps now
			m_stepAnchor = -1;
		}
		m_arrangerChain = std::move(shown);
		// A list is built again only when it changed, so that a name being typed stays; the row playing is .current.
		const auto list = [this](
							  const char* selector, const std::string& rml, const char* key, const std::string& playing)
		{
			Rml::Element* element = m_root->QuerySelector(selector);
			if (element == nullptr)
				return;
			if (element->GetAttribute<Rml::String>("rows", "") != rml)
			{
				element->SetAttribute("rows", rml);
				element->SetInnerRML(rml);
			}
			for (int i = 0; i < element->GetNumChildren(); ++i)
			{
				Rml::Element* row = element->GetChild(i);
				setClass(*row, "current", row->GetAttribute<Rml::String>(key, "") == playing);
			}
		};
		list(".inspector-arranger-steps", chain, "step", std::to_string(m_arrangerPlaying.value("step", -1)));
		if (const Rml::Element* element = m_root->QuerySelector(".inspector-arranger-steps"))
			for (int i = 0; i < element->GetNumChildren(); ++i)
			{
				Rml::Element* row = element->GetChild(i);
				const int index = row->GetAttribute<int>("step", -1);
				setClass(*row, "selected",
					std::find(m_selectedSteps.begin(), m_selectedSteps.end(), index) != m_selectedSteps.end());
			}
		list(".inspector-arranger-events", events, "event",
			std::to_string(m_arrangerPlaying.value("event", uint64_t{0})));
		if (Rml::Element* select = m_root->QuerySelector("select[control=arrangerJumpMode]"))
			widgets::fill(*select,
				{{"none", "None"}, {"4bars", "4 Bars"}, {"2bars", "2 Bars"}, {"1bar", "1 Bar"}, {"1beat", "1 Beat"},
					{"end", "End"}},
				arranger.value("jumpMode", std::string("none")));
	}

	void Inspector::showSignatureEvents()
	{
		if (m_project == nullptr || !m_root)
			return;
		m_metronome = readClickPatterns(
			m_read < m_metronomeHanded ? m_metronomeEvent : m_project->value("metronome", Json::object()));
		std::string rows;
		for (const Json& change : m_project->value("signatures", Json::array()))
		{
			const int64_t bar = change.value("bar", int64_t{0});
			const int numerator = change.value("numerator", 4);
			const int denominator = change.value("denominator", 4);
			std::vector<uint8_t> accents = change.value("clickPattern", std::vector<uint8_t>());
			if (accents.empty())
				accents =
					engine::metronome::patternFor(m_metronome, time::TimeSignature{numerator, denominator}).accents;
			rows += R"(<div class="inspector-row signature-event-row" signature-bar=")" + std::to_string(bar) + R"(">)";
			rows += R"(<textdisplay class="inspector-label signature-event-bar" control="signatureEventBar" value=")" +
				std::to_string(bar + 1) + R"(")" + (bar == 0 ? " disabled" : "") + "/>";
			rows += R"(<textdisplay class="signature-event-name" control="signatureEventSignature" value=")" +
				std::to_string(numerator) + "/" + std::to_string(denominator) + R"("/>)";
			rows += R"(<button class="signature-event-pattern" title="Click Pattern">)" + clickPatternText(accents) +
				"</button></div>";
		}
		if (m_signatureRows != rows)
		{
			m_signatureRows = rows;
			if (Rml::Element* list = m_root->QuerySelector(".inspector-signature-events"))
				list->SetInnerRML(rows);
		}
		syncSignaturePattern();
	}

	void Inspector::openSignaturePattern(int64_t bar)
	{
		if (m_project == nullptr || !m_root || m_root->GetOwnerDocument() == nullptr)
			return;
		for (const Json& change : m_project->value("signatures", Json::array()))
		{
			if (change.value("bar", int64_t{0}) != bar)
				continue;
			const time::TimeSignature signature{change.value("numerator", 4), change.value("denominator", 4)};
			std::vector<uint8_t> accents = change.value("clickPattern", std::vector<uint8_t>());
			if (accents.empty())
				accents = engine::metronome::patternFor(m_metronome, signature).accents;
			if (m_clickEditor.isOpen())
				m_clickEditor.close();
			m_clickEditor.open(
				*m_root->GetOwnerDocument(), signature, bar, std::vector<int>(accents.begin(), accents.end()));
			return;
		}
	}

	void Inspector::syncSignaturePattern()
	{
		if (!m_clickEditor.isOpen() || m_project == nullptr)
			return;
		for (const Json& change : m_project->value("signatures", Json::array()))
		{
			if (change.value("bar", int64_t{0}) != m_clickEditor.bar())
				continue;
			const time::TimeSignature signature{change.value("numerator", 4), change.value("denominator", 4)};
			// The event went, or has another signature now: the editor closes, as it does on the lane.
			if (!(signature == m_clickEditor.signature()))
				break;
			std::vector<uint8_t> accents = change.value("clickPattern", std::vector<uint8_t>());
			if (accents.empty())
				accents = engine::metronome::patternFor(m_metronome, signature).accents;
			m_clickEditor.setAccents(std::vector<int>(accents.begin(), accents.end()));
			return;
		}
		m_clickEditor.close();
	}

	void Inspector::changeSignatureEvent(Rml::Element& control, const std::string& name, const std::string& value)
	{
		// The event a bar or signature was typed for (pp. 183-184), as the row still names it.
		const Rml::Element* row = control.Closest(".signature-event-row");
		if (row == nullptr || m_project == nullptr)
			return;
		const int64_t bar = row->GetAttribute<int64_t>("signature-bar", -1);
		int numerator = 4;
		int denominator = 4;
		bool found = false;
		for (const Json& each : m_project->value("signatures", Json::array()))
			if (each.value("bar", int64_t{0}) == bar)
			{
				numerator = each.value("numerator", 4);
				denominator = each.value("denominator", 4);
				found = true;
				break;
			}
		if (!found)
			return;
		Json event = {{"bar", bar}};
		if (name == "signatureEventSignature")
		{
			const std::optional<std::pair<int, int>> signature = parseSignature(value);
			// Text that isn't a signature and the one it is already change nothing and add no undo step.
			if (!signature || (signature->first == numerator && signature->second == denominator))
			{
				m_stale = true;
				return;
			}
			event["numerator"] = signature->first;
			event["denominator"] = signature->second;
		}
		else
		{
			// Bar numbers show from 1; the first event stays at the first bar.
			const std::optional<int64_t> shown = parseBarNumber(value);
			if (bar == 0 || !shown || *shown - 1 == bar)
			{
				m_stale = true;
				return;
			}
			event["to"] = *shown - 1;
		}
		m_binding.send("signature.set", {{"events", Json::array({std::move(event)})}}, whenRefused());
	}

	void Inspector::changeStep(Rml::Element& control, const std::string& name, const std::string& value)
	{
		// Repeats (1 to 999) and the repeat mode of a step of the active chain, as the list shows it (p. 409).
		const Rml::Element* row = control.GetParentNode();
		Json steps = m_arrangerChain.value("steps", Json::array());
		const int index = row != nullptr ? row->GetAttribute<int>("step", -1) : -1;
		if (index < 0 || static_cast<size_t>(index) >= steps.size())
			return;
		Json& step = steps[static_cast<size_t>(index)];
		if (name == "arrangerMode")
		{
			// A select built with the step's own mode sends it once on its next update: nothing to show again then,
			// or the list would be built again every frame.
			if (step.value("mode", std::string()) == value)
				return;
			step["mode"] = value;
		}
		else
		{
			const std::optional<float> number = widgets::parse(value);
			if (number)
				step["repeats"] = std::clamp(static_cast<int>(std::lround(*number)), 1, 999);
		}
		// What it is already, or text that isn't a number: the row shows the step as it is again.
		const auto again = [this, alive = std::weak_ptr<bool>(m_alive)]
		{
			if (alive.expired() || !m_root)
				return;
			if (Rml::Element* list = m_root->QuerySelector(".inspector-arranger-steps"))
				list->SetAttribute("rows", "");
			m_stale = true;
		};
		if (step == m_arrangerChain.at("steps").at(static_cast<size_t>(index)))
		{
			again();
			return;
		}
		m_binding.send("arranger.setChain", {{"chain", m_arrangerChain.value("chain", Json())}, {"steps", steps}},
			[again](const engine::Result& result)
			{
				if (!result.ok())
					again();
			});
	}

	void Inspector::followArranger(const Json& status)
	{
		if (Json playing = status.value("arranger", Json::object()); playing != m_arrangerPlaying)
		{
			m_arrangerPlaying = std::move(playing);
			m_stale = true;
		}
	}

	void Inspector::readArrangerPlaying()
	{
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followArranger(result.value);
			});
	}

	void Inspector::readInPlace()
	{
		m_binding.send("editor.inPlace", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				std::set<uint64_t> open;
				for (const Json& track : result.value.at("tracks"))
					open.insert(track.get<uint64_t>());
				// Only a change shows again: showing in between would put back fields with edits under way.
				if (open != m_inPlace)
				{
					m_inPlace = std::move(open);
					m_stale = true;
				}
			});
	}

	void Inspector::show()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		const Json* track = m_track == 0 ? nullptr : findIn(m_project, "tracks", m_track);
		setClass(root, "empty", track == nullptr);
		const Json* channel = track == nullptr ? nullptr : findIn(m_project, "channels", track->at("channel"));
		m_channel = channel != nullptr ? *channel : Json();
		if (channel != nullptr)
		{
			// Choices belong to channels, including every channel a Shift+Alt input choice changed. The array
			// preserves null choices (Any or Off) through the binding's JSON merge patch.
			const std::string id = channel->at("id").dump();
			for (const char* name : {"input", "midiInput", "midiOutput", "output", "midiChannel", "device", "patch",
					 "mute", "recordEnable", "monitor"})
			{
				const bool midiRouting = std::string(name) == "midiInput" || std::string(name) == "midiOutput";
				const std::string key = midiRouting
					? m_stepOwner + "choice " + name
					: stepKey(m_stepOwner, channel->at("id"), "choice " + std::string(name));
				if (const Json* shown = m_binding.shown(key, m_read); shown != nullptr && shown->at(0).contains(id))
					for (const auto& [field, value] : shown->at(0).at(id).items())
						m_channel[field] = value;
			}
			channel = &m_channel;
		}
		// A divider drag ends without moving it when the inspector shows another channel.
		if (m_dividerTo >= 0 && (channel == nullptr || channel->at("id") != m_dividerChannel))
			m_dividerTo = -1;
		if (track == nullptr)
			return;
		m_showing = true;
		const std::string type = track->at("type").get<std::string>();
		const bool vca = channel != nullptr && type == "vca";            // a VCA fader: a fader and buttons
		const bool audio = channel != nullptr && type != "midi" && !vca; // a MIDI channel has no audio
		const auto element = [&root](const std::string& selector) { return root.QuerySelector(selector); };
		const auto available = [&element](const std::string& selector, bool yes)
		{
			if (Rml::Element* found = element(selector))
				setClass(*found, "unavailable", !yes);
		};

		if (Rml::Element* name = element("textdisplay.inspector-name"))
			name->SetAttribute("value", track->at("name").get<std::string>());
		// The track's color swatch before its name (#1316): the track's color, user data, or none for the default
		// color. Only a swatch with a color has the attribute, which the themes select, as the track list's strip
		// (#1314).
		if (Rml::Element* swatch = element(".inspector-color"))
		{
			const Json color = track->value("color", Json());
			if (color.is_string())
			{
				swatch->SetAttribute("color", color.get<std::string>());
				swatch->SetProperty("background-color", color.get<std::string>());
			}
			else
			{
				swatch->RemoveAttribute("color");
				swatch->RemoveProperty("background-color");
			}
		}
		// Colorize Tracks and Folder Tracks (reference manual pp. 1621-1622): the name and Basics, which holds the
		// track's controls, in the track's color with the strength as its alpha, marked colorized, as the track list's
		// rows. A color that isn't #rrggbb, which a project file can have, tints nothing.
		{
			const Json color = track->value("color", Json());
			const bool colorized = color.is_string() && engine::isColor(color.get<std::string>()) &&
				(type == "folder" ? m_colorizeFolders : m_colorizeTracks);
			const auto alpha = static_cast<size_t>(std::lround(static_cast<double>(m_colorStrength) * 255.0 / 100.0));
			const std::string_view digits = "0123456789abcdef";
			for (const char* selector : {".inspector-header", "[section=basics]"})
				if (Rml::Element* tinted = element(selector))
				{
					setClass(*tinted, "colorized", colorized);
					if (colorized)
						tinted->SetProperty("background-color",
							color.get<std::string>() + digits.at(alpha / 16) + digits.at(alpha % 16));
					else
						tinted->RemoveProperty("background-color");
				}
		}
		for (const char* section : {"basics", "routing", "notepad"})
			available("[section=" + std::string(section) + "]",
				channel != nullptr && (!vca || std::string(section) != "routing"));
		available("[section=inserts]", audio);
		available("[section=sends]", audio);
		const bool noteTrack = channel != nullptr && (type == "midi" || type == "instrument");
		available("[section=modifiers]", noteTrack);
		available("[section=midiInserts]", noteTrack);
		available("[section=midiSends]", noteTrack);
		available("[section=noteExpression]", noteTrack);
		// Quick Controls (pp. 1007-1010, #195): the track types that have a channel.
		available("[section=quickControls]", channel != nullptr);
		// Edit In-Place (p. 1259), checked while the track's in-place editor is open.
		available("button[control=editInPlace]", noteTrack);
		if (Rml::Element* button = element("button[control=editInPlace]"))
		{
			if (m_inPlace.count(m_track) != 0)
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
		// Follow Chord Track (reference manual pp. 1338-1340), while the project has a chord track.
		const Json chords = m_project->value("chords", Json::object());
		available("[section=chords]", noteTrack && chords.value("track", 0) != 0);
		if (noteTrack)
		{
			Json follow = {
				{"mode", "off"}, {"voice", "soprano"}, {"voicings", "chordTrack"}, {"master", 0}, {"liveInput", "off"}};
			for (const Json& each : chords.value("follow", Json::array()))
				if (each.at("track") == m_track)
					follow = each;
			const std::string mode = follow.at("mode").get<std::string>();
			const auto fill = [&element](const char* control, const Options& options, const std::string& value)
			{
				if (Rml::Element* select = element("select[control=" + std::string(control) + "]"))
					widgets::fill(*select, options, value);
			};
			fill("followChords",
				{{"off", "Off"}, {"chordsAndScales", "Chords & Scales"}, {"chords", "Chords"}, {"scales", "Scales"},
					{"rootNotes", "Root Notes"}, {"voicings", "Voicings"}, {"singleVoice", "Single Voice"}},
				mode);
			fill("followVoice", {{"soprano", "Soprano"}, {"alto", "Alto"}, {"tenor", "Tenor"}, {"bass", "Bass"}},
				follow.at("voice").get<std::string>());
			fill("followVoicings",
				{{"chordTrack", "Chord Track"}, {"basic", "Basic"}, {"piano", "Piano"}, {"guitar", "Guitar"}},
				follow.at("voicings").get<std::string>());
			Options masters = {{"0", "None"}};
			for (const Json& each : m_project->at("tracks"))
				if ((each.at("type") == "midi" || each.at("type") == "instrument") && each.at("id") != m_track)
					masters.emplace_back(
						std::to_string(each.at("id").get<uint64_t>()), each.at("name").get<std::string>());
			fill("followMaster", masters, std::to_string(follow.at("master").get<uint64_t>()));
			fill("liveInput", {{"off", "Off"}, {"chords", "Chords"}, {"scales", "Scales"}},
				follow.at("liveInput").get<std::string>());
			available("[row=followVoice]", mode == "singleVoice");
			available("[row=followMaster]", mode == "singleVoice");
			available("[row=followVoicings]", mode == "voicings" || mode == "singleVoice");
		}
		// The chord track's settings.
		available("[section=chordTrack]", type == "chord");
		if (type == "chord")
		{
			const Json voicing = chords.value("voicing", Json::object());
			const std::string library = voicing.value("library", std::string("basic"));
			if (Rml::Element* select = element("select[control=chordVoicingLibrary]"))
				widgets::fill(*select, {{"basic", "Basic"}, {"piano", "Piano"}, {"guitar", "Guitar"}}, library);
			Options styles;
			for (const auto& [value, label] : std::vector<std::pair<const char*, const char*>>{{"triads", "Triads"},
					 {"triadsMaj9", "Triads with maj9"}, {"triadsMaj9Min9", "Triads with maj9 and min9"},
					 {"fourNote", "4-Note Chords"}, {"fourNoteOpen", "4-Note Chords (Open Jazz)"},
					 {"fiveNote", "5-Note Chords"}})
				if (library == "piano")
					styles.emplace_back(value, label);
			if (library == "guitar")
				styles = {{"triads", "Triads"}, {"fourNote", "4-Note Chords"}, {"threeString", "3-String Triads"},
					{"modernJazz", "Modern Jazz"}};
			std::string style = voicing.value("style", std::string());
			if (style.empty() && !styles.empty())
				style = styles.front().first;
			if (Rml::Element* select = element("select[control=chordVoicingStyle]"))
				widgets::fill(*select, styles, style);
			available("[row=chordVoicingStyle]", library != "basic");
			available("[row=chordOctaveOffset]", library == "basic");
			for (const char* row : {"chordPianoOptions", "chordLowestRoot", "chordLowest", "chordHighest"})
				available("[row=" + std::string(row) + "]", library == "piano");
			for (const auto& [control, key] : {std::pair{"chordAdaptiveVoicings", "adaptiveVoicings"},
					 std::pair{"chordAutomaticScales", "automaticScales"},
					 std::pair{"chordAcousticFeedback", "acousticFeedback"}})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
					checked(*button, chords.value(key, false));
			for (const auto& [control, key] : {std::pair{"chordAddRoot", "addRoot"},
					 std::pair{"chordDuplicateRoot", "duplicateRoot"}, std::pair{"chordFattenUp", "fattenUp"}})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
					checked(*button, voicing.value(key, false));
			for (const auto& [control, value] : {std::pair{"chordOctaveOffset", chords.value("octaveOffset", 0)},
					 std::pair{"chordLowestRoot", voicing.value("lowestRoot", 36)},
					 std::pair{"chordLowest", voicing.value("lowest", 52)},
					 std::pair{"chordHighest", voicing.value("highest", 84)},
					 std::pair{"chordShift",
						 static_cast<int>(chords.value("shiftChords", int64_t{0}) / g_ticksPerShownTick)}})
				if (Rml::Element* field = element("valuefield[control=" + std::string(control) + "]"))
					field->SetAttribute("value", std::to_string(value));
		}
		// The signature track's events and their click patterns (reference manual pp. 183, 321).
		available("[section=signature]", type == "signature");
		if (type == "signature")
			showSignatureEvents();
		// The arranger track's lists and jump mode.
		available("[section=arranger]", type == "arranger");
		available(".inspector-arranger-editor", static_cast<bool>(m_openArranger));
		if (type == "arranger")
			showArranger();
		// The track's articulation map (#175, reference manual pp. 1263, 1286), and the setup for the maps.
		available("[section=articulations]", noteTrack);
		if (Rml::Element* maps = element("select[control=articulationMap]"); maps != nullptr && noteTrack)
		{
			Options options = {{"0", "No Map"}};
			for (const Json& map : m_project->value("articulationMaps", Json::array()))
				options.emplace_back(std::to_string(map.at("id").get<uint64_t>()), map.at("name").get<std::string>());
			widgets::fill(*maps, options, std::to_string(track->value("articulationMap", uint64_t{0})));
		}
		available(".inspector-articulation-setup", noteTrack && m_setupArticulations);
		available(".inspector-edit", channel != nullptr && m_editChannel);
		const bool records = type == "audio" || type == "instrument" || type == "midi" || vca;
		available("button[control=record]", records);
		available("button[control=monitor]", records);
		available(".inspector-retrospective", noteTrack);
		// Freeze Channel (reference manual pp. 220, 991-993), lit while the track is frozen; only audio and instrument
		// tracks freeze.
		const bool freezable = type == "audio" || type == "instrument";
		available("button[control=freeze]", freezable);
		if (Rml::Element* button = element("button[control=freeze]"))
			checked(*button, !track->value("frozen", Json()).is_null());
		// Switch Time Base (reference manual pp. 179-181, 229), checked when linear.
		available("button[control=timeBase]", records || type == "group" || type == "effect");
		if (Rml::Element* button = element("button[control=timeBase]"))
		{
			if (track->at("timeBase") == "linear")
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
		available("[row=volume]", audio || vca);
		available("[row=pan]", audio);
		available("[row=input]", type == "audio" || noteTrack);
		// A MIDI track's patch (pp. 1108, 1113): by its device's patches, or by bank and program without one.
		const Json* device = nullptr;
		if (channel != nullptr && type == "midi")
			if (const auto found = m_devices.find(channel->value("device", std::string())); found != m_devices.end())
				device = &*found;
		available("[row=midiChannel]", type == "midi");
		available("[row=device]", type == "midi");
		available("[row=bank]", type == "midi" && device == nullptr);
		available("[row=program]", type == "midi");
		available("[row=inputTransformer]", noteTrack);
		// The track's versions (reference manual pp. 231-232, docs/features/track-versions.md).
		const bool versioned = type == "audio" || type == "instrument" || type == "midi";
		available("[section=trackVersions]", versioned);
		if (versioned)
			showVersions(*track);
		if (channel != nullptr)
		{
			for (const auto& [control, key] :
				{std::pair{"mute", "mute"}, std::pair{"record", "recordEnable"}, std::pair{"monitor", "monitor"}})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
				{
					if (channel->value(key, false))
						button->SetAttribute("checked", "");
					else
						button->RemoveAttribute("checked");
				}
			// S and L, which take their clicks themselves (Click), as the mixer's do.
			for (const char* control : {"solo", "listen"})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
					setClass(*button, "checked", channel->value(control, false));
			if (Rml::Element* solo = element("button[control=solo]"))
				setClass(*solo, "defeated", channel->value("soloDefeat", false));
			available("button[control=listen]", type != "midi"); // MIDI channels have no audio to listen to
			const auto key = [this, channel](const char* name)
			{ return stepKey(m_stepOwner, channel->at("id"), name); };
			if (Rml::Element* volume = element("valuefield[control=volume]"); volume != nullptr && (audio || vca))
			{
				volume->SetAttribute("max", widgets::format(m_project->value("maxVolume", 6.0F)));
				setAttribute(
					*volume, "value", fieldValue(key("volume"), widgets::format(channel->at("volume").get<float>())));
			}
			if (Rml::Element* pan = element("valuefield[control=pan]"); pan != nullptr && audio)
				setAttribute(
					*pan, "value", fieldValue(key("pan"), widgets::format(channel->at("pan").get<float>() * 100.0F)));
			const auto id = channel->at("id").get<uint64_t>();
			if (Rml::Element* output = element("select[control=output]"))
			{
				Options choices = outputChoices(*m_project, type, id);
				std::string value = channel->at("output").dump();
				if (type == "midi")
				{
					const std::string port = channel->value("midiPort", std::string());
					const std::string named = channel->value("device", std::string());
					addOutputPorts(choices, port);
					for (const auto& entry : m_devices.items())
						choices.emplace_back("device:" + entry.key(), entry.key() + " (Device)");
					if (!named.empty() && !m_devices.contains(named))
						choices.emplace_back("device:" + named, named + " (not installed)");
					if (!port.empty())
						value = port;
					else if (channel->at("output") == 0 && !named.empty())
						value = "device:" + named;
				}
				widgets::fill(*output, choices, value);
			}
			if (Rml::Element* input = element("select[control=input]"); input != nullptr && type == "audio")
				widgets::fill(
					*input, inputChoices(*m_project, id), std::to_string(channel->at("input").get<uint64_t>()));
			// A MIDI or instrument track's MIDI input: all MIDI inputs, the chord pads (reference manual p. 1367),
			// none, or a single MIDI input (p. 348, #641), also one that isn't there now.
			if (Rml::Element* input = element("select[control=input]");
				input != nullptr && (type == "midi" || type == "instrument"))
			{
				if (!m_portsAsked)
				{
					m_portsAsked = true;
					m_binding.send("midi.ports", Json::object(),
						[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
						{
							if (!alive.expired() && result.ok())
								readPorts(result.value);
						});
				}
				widgets::Options inputs{
					{"all", "All MIDI Inputs"}, {"chordPads", "Chord Pads"}, {"none", "Not Connected"}};
				inputs.insert(inputs.end(), m_inputPorts.begin(), m_inputPorts.end());
				const std::string midiInput = channel->value("midiInput", std::string("all"));
				if (std::none_of(
						inputs.begin(), inputs.end(), [&](const auto& each) { return each.first == midiInput; }))
					inputs.emplace_back(midiInput, midiInput);
				widgets::fill(*input, inputs, midiInput);
			}
			if (type == "midi")
			{
				// The MIDI channel its patch, MIDI volume and pan go out on (reference manual p. 349): Any or 1-16.
				Options midiChannels{{"any", "Any"}};
				for (int number = 0; number < 16; ++number)
					midiChannels.emplace_back(std::to_string(number), std::to_string(number + 1));
				const Json midiChannel = channel->value("midiChannel", Json());
				if (Rml::Element* select = element("select[control=midiChannel]"))
					widgets::fill(*select, midiChannels,
						midiChannel.is_number_integer() ? std::to_string(midiChannel.get<int>()) : "any");
				const std::string named = channel->value("device", std::string());
				Options devices{{"", "No Device"}};
				for (const auto& [name, value] : m_devices.items())
					devices.emplace_back(name, name);
				if (!named.empty() && device == nullptr)
					devices.emplace_back(named, named + " (not installed)");
				if (Rml::Element* select = element("select[control=device]"))
					widgets::fill(*select, devices, named);
				const Json bank = channel->value("bank", Json());
				if (Rml::Element* program = element("select[control=program]"))
					widgets::fill(*program, midipatches::options(m_devices, *channel), midipatches::value(*channel));
				if (Rml::Element* field = element("textdisplay[control=bank]"))
					field->SetAttribute(
						"value", bank.is_number_integer() ? std::to_string(bank.get<int>() + 1) : "Off");
			}
			// The input transformer (reference manual pp. 1097, 1393): its mode, and Open Panel... while it is on.
			if (Rml::Element* select = element("select[control=inputTransformer]"); select != nullptr && noteTrack)
			{
				const std::string mode = inputTransformerMode(*channel);
				Options modes = {{"off", "Off"}, {"project", "Project"}, {"track", "Track"}};
				if (mode != "off")
					modes.emplace_back("open", "Open Panel...");
				widgets::fill(*select, modes, mode);
			}
			if (noteTrack && channel->contains("modifiers"))
				showModifiers(channel->at("modifiers"));
			if (noteTrack && channel->contains("midiInserts"))
				for (const char* section : {"midiInserts", "midiSends"})
					showMidiEffects(section, channel->at(section));
			if (noteTrack && channel->contains("noteExpression"))
			{
				// The expressions that the track's notes have points of, for Show only used Expressions (p. 1302).
				m_usedExpressions.clear();
				for (const Json& part : m_project->value("midiParts", Json::array()))
					if (part.at("track") == m_track)
						for (const Json& note : part.at("notes"))
							for (const Json& point : note.value("expressions", Json::array()))
								m_usedExpressions.insert(point.at("type").get<std::string>());
				showNoteExpression(channel->at("noteExpression"));
			}
			showQuickControls();
			if (audio)
				showSends();

			// The inserts: the channel's plugin slots, with their control panels, bypass and deactivate.
			if (audio)
				showInserts(*channel);

			// The notepad, unless the user is typing in it.
			auto* notes = rmlui_dynamic_cast<Rml::ElementFormControlTextArea*>(element("textarea.notepad"));
			Rml::Context* context = root.GetContext();
			if (notes != nullptr && (context == nullptr || context->GetFocusElement() != notes))
				notes->SetValue(channel->value("notes", std::string()));
		}
		if (m_refillEffectMenu)
		{
			m_refillEffectMenu = false;
			if (m_effectMenu.get() != nullptr && m_effectMenu->IsClassSet("open"))
				fillEffectMenu();
		}
		m_showing = false;
	}

	void Inspector::showVersions(const Json& track)
	{
		Rml::Element& root = *m_root.get();
		const auto element = [&root](const std::string& selector) { return root.QuerySelector(selector); };
		const Json& versions = track.at("versions");
		const Json& active = track.at("activeVersion");
		// A track that has versions always has at least the one it doesn't store (versionsOf).
		const Json* shown = &versions.front();
		for (const Json& version : versions)
			if (version.at("id") == active)
				shown = &version;
		// The name, unless the user is typing a new one.
		Rml::Element* field = element("textdisplay[control=versionName]");
		Rml::Context* context = root.GetContext();
		if (field != nullptr && (context == nullptr || context->GetFocusElement() != field))
			field->SetAttribute("value", shown->at("name").get<std::string>());
		if (Rml::Element* id = element(".inspector-version-id"))
			id->SetInnerRML(std::to_string(shown->at("id").get<int>()));
		// The indicator shows that there is more than one version.
		if (Rml::Element* section = element("[section=trackVersions]"))
			setClass(*section, "multiple", versions.size() > 1);
		// The list, in which a click activates a version on every selected track; the active one is selected.
		std::string rml;
		for (const Json& version : versions)
			rml += std::string(R"(<div class="list-item inspector-version)") +
				(version.at("id") == active ? " selected" : "") + R"(" version=")" +
				std::to_string(version.at("id").get<int>()) + R"("><span class="name">)" +
				Rml::StringUtilities::EncodeRml(version.at("name").get<std::string>()) + R"(</span><span class="id">)" +
				std::to_string(version.at("id").get<int>()) + "</span></div>";
		if (Rml::Element* list = element(".inspector-versions"); list != nullptr && list->GetInnerRML() != rml)
			list->SetInnerRML(rml);
		// Delete needs a version to delete.
		if (Rml::Element* button = element(".inspector-version-remove"))
			setClass(*button, "unavailable", versions.size() < 2);
	}

	std::vector<uint64_t> Inspector::versioned() const
	{
		std::vector<uint64_t> tracks;
		for (const uint64_t id : m_selected)
			if (const Json* track = findIn(m_project, "tracks", id);
				track != nullptr && hasVersions(track->at("type").get<std::string>()))
				tracks.push_back(id);
		return tracks;
	}

	void Inspector::versionCommand(const char* command)
	{
		if (const std::vector<uint64_t> tracks = versioned(); !tracks.empty())
			m_binding.send(command, {{"tracks", tracks}}, whenRefused());
	}

	void Inspector::showModifiers(const Json& modifiers)
	{
		Rml::ElementList controls;
		m_root->QuerySelectorAll(controls, "[section=modifiers] [control]");
		for (Rml::Element* control : controls)
		{
			const auto name = control->GetAttribute<Rml::String>("control", "");
			const std::vector<std::string> path = modifierPath(name);
			const Json& value = modifiers.at(path[0]);
			if (path[0] == "bypass")
			{
				if (value == true)
					control->SetAttribute("checked", "");
				else
					control->RemoveAttribute("checked");
				continue;
			}
			const size_t index = path.size() > 1 && path[1] == "1" ? 1 : 0;
			if (path.size() == 3 && path[2] == "target")
			{
				widgets::fill(*control, path[0] == "random" ? randomTargets() : rangeTargets(),
					value.at(index).at("target").get<std::string>());
				continue;
			}
			double shown = 0.0;
			if (path.size() == 1)
			{
				shown = value.get<double>();
			}
			else if (path.size() == 2)
			{
				shown = value.at(index).get<double>();
			}
			else
			{
				const Json& each = value.at(index);
				shown = each.at(path[2]).get<double>();
				// A generator's limits follow its target: ticks for positions and lengths.
				if (path[0] == "random")
				{
					const bool ticks = showsTicks(each);
					const int64_t limit = ticks ? engine::midi::g_maxRandomTicks / g_ticksPerShownTick : 127;
					setAttribute(*control, "min", std::to_string(-limit));
					setAttribute(*control, "max", std::to_string(limit));
					if (ticks)
						shown /= static_cast<double>(g_ticksPerShownTick);
				}
			}
			setAttribute(*control, "value",
				fieldValue(stepKey(m_stepOwner, m_channel.at("id"), name),
					widgets::format(static_cast<float>(std::round(shown) + 0.0)))); // not -0
		}
	}

	void Inspector::hideControllers(const Json& hidden)
	{
		m_hiddenControllers.reset();
		for (const Json& number : hidden)
			m_hiddenControllers.set(number.get<size_t>() % m_hiddenControllers.size());
		m_stale = true; // the next update shows the expression rows and Input's controllers
	}

	void Inspector::showNoteExpression(const Json& setup)
	{
		const auto [low, high] = engine::expressionRange(static_cast<plugin::NoteExpression>(m_expression));
		Json selected = {{"input", "none"}, {"min", low}, {"max", high}};
		std::array<std::string, engine::g_pointExpressionNames.size()> shorts;
		for (const Json& input : setup.at("inputs"))
		{
			const std::string type = input.at("type").get<std::string>();
			size_t index = 0;
			while (index < shorts.size() && type != engine::g_pointExpressionNames.at(index))
				++index;
			if (index == shorts.size())
				continue;
			shorts.at(index) = inputShort(input.at("input").get<std::string>());
			if (index == m_expression)
				selected = input;
		}
		const Json hidden = setup.value("hidden", Json::array());
		Rml::ElementList rows;
		m_root->QuerySelectorAll(rows, "[section=noteExpression] [expression]");
		for (Rml::Element* row : rows)
		{
			const size_t index = std::min(row->GetAttribute<size_t>("expression", 0), shorts.size() - 1);
			setClass(*row, "selected", index == m_expression);
			// Visibility (#2120, p. 1301), and the used expressions marked with an asterisk, the others hidden with
			// Show only used Expressions (p. 1302).
			const std::string type = engine::g_pointExpressionNames.at(index);
			const bool used = m_usedExpressions.count(type) != 0;
			const size_t firstController = plugin::expressionId(plugin::NoteExpression::MidiControlFirst);
			const bool controllerHidden = index >= firstController && m_hiddenControllers.test(index - firstController);
			setClass(*row, "unavailable", controllerHidden || (m_onlyUsed && !used));
			if (Rml::Element* visible = row->QuerySelector("[control=noteExpression-visible]"))
			{
				if (std::find(hidden.begin(), hidden.end(), type) == hidden.end())
					visible->SetAttribute("checked", "");
				else
					visible->RemoveAttribute("checked");
			}
			const std::string name = (used ? "*" : "") + expressionLabel(index);
			if (Rml::Element* label = row->QuerySelector(".expression-name");
				label != nullptr && label->GetInnerRML() != name)
				label->SetInnerRML(name);
			if (Rml::Element* in = row->QuerySelector(".expression-in");
				in != nullptr && index < shorts.size() && in->GetInnerRML() != shorts.at(index))
				in->SetInnerRML(shorts.at(index));
		}
		const auto control = [this](const std::string& name)
		{ return m_root->QuerySelector("[section=noteExpression] [control=noteExpression-" + name + "]"); };
		for (const auto& [name, on] :
			{std::make_pair("bypass", setup.at("bypass") == true), std::make_pair("learn", m_learning)})
			if (Rml::Element* button = control(name))
			{
				if (on)
					button->SetAttribute("checked", "");
				else
					button->RemoveAttribute("checked");
			}
		if (Rml::Element* item = m_expressionMenu ? m_expressionMenu->QuerySelector(".expression-used") : nullptr)
		{
			if (m_onlyUsed)
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		}
		if (Rml::Element* input = control("input"))
			widgets::fill(*input, expressionInputs(m_hiddenControllers, selected.at("input").get<std::string>()),
				selected.at("input").get<std::string>());
		// Parameter Color (p. 1301): Default, the theme's, or a color of the project's color set, which the swatch
		// shows; a color no longer in the set is listed as it is.
		std::string color;
		for (const Json& each : setup.value("colors", Json::array()))
			if (each.at("type") == engine::g_pointExpressionNames.at(m_expression))
				color = each.at("color").get<std::string>();
		Options colors = {{"", "Default"}};
		for (const Json& each : m_project->value("colors", Json::array()))
			colors.emplace_back(each.at("color").get<std::string>(), each.at("name").get<std::string>());
		if (std::none_of(colors.begin(), colors.end(), [&color](const auto& option) { return option.first == color; }))
			colors.emplace_back(color, color);
		if (Rml::Element* select = control("color"))
			widgets::fill(*select, colors, color);
		if (Rml::Element* swatch =
				m_root->QuerySelector("[section=noteExpression] [row=expressionColor] .color-swatch"))
		{
			if (color.empty())
				swatch->RemoveProperty(Rml::PropertyId::BackgroundColor);
			else
				swatch->SetProperty("background-color", color); // the color the user picked, user data
		}
		for (const char* end : {"max", "min"})
			if (Rml::Element* field = control(end))
			{
				setAttribute(*field, "min", widgets::format(static_cast<float>(low)));
				setAttribute(*field, "max", widgets::format(static_cast<float>(high)));
				setAttribute(*field, "value", widgets::format(selected.at(end).get<float>(), 2));
			}
	}

	void Inspector::sendExpressionInput(Json change)
	{
		if (m_track == 0)
			return;
		change["type"] = engine::g_pointExpressionNames.at(m_expression);
		m_binding.send(
			"noteExpression.set", {{"track", m_track}, {"inputs", Json::array({std::move(change)})}}, whenRefused());
	}

	void Inspector::showQuickControls()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		const auto element = [&root](const std::string& selector) { return root.QuerySelector(selector); };
		// R lit while the assigned parameters' lanes all read, W while every assigned parameter's lane writes (p.
		// 1007).
		const std::vector<QuickLane> lanes = quickLanes();
		bool anyLane = false;
		bool reading = true;
		bool writing = !lanes.empty();
		for (const QuickLane& each : lanes)
		{
			anyLane = anyLane || each.lane != nullptr;
			reading = reading && (each.lane == nullptr || each.lane->at("read") == true);
			writing = writing && each.lane != nullptr && each.lane->at("write") == true;
		}
		reading = reading && anyLane;
		if (Rml::Element* button = element("[control=quickControls-read]"))
			checked(*button, reading);
		if (Rml::Element* button = element("[control=quickControls-write]"))
			checked(*button, writing);
		if (Rml::Element* button = element("[control=quickControls-learn]"))
			checked(*button, m_quickLearning);
		// Get Default QCs from Plug-in (p. 1010) needs a track that plays an instrument: its own, or as a MIDI track
		// the one of the channel it plays into.
		if (Rml::Element* item = m_quickMenu ? m_quickMenu->QuerySelector(".quickcontrols-defaults") : nullptr)
		{
			const auto plays = [](const Json* channel)
			{ return channel != nullptr && !channel->value("instrument", std::string()).empty(); };
			const bool any = m_channel.is_object() &&
				(plays(&m_channel) || plays(findIn(m_project, "channels", m_channel.value("output", Json()))));
			if (any)
				item->RemoveAttribute("disabled");
			else
				item->SetAttribute("disabled", "");
		}
		// The parameters a slot can be assigned: No Parameter, then the track's channel's, by their targets as
		// quickControl.assign takes them.
		Options assignments = {{"", "No Parameter"}};
		for (const Json& parameter : m_quickParameters)
			assignments.emplace_back(parameter.at("target").dump(), parameter.at("name").get<std::string>());
		for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
		{
			const std::string prefix = "quickControl-" + std::to_string(slot);
			const Json item = slot < m_quickControls.size() ? m_quickControls.at(slot) : Json::object();
			const Json target = item.value("target", Json());
			Options choices = assignments;
			// Another track's parameter (p. 1012) shows with that track's name.
			if (target.is_object() && target.contains("track"))
			{
				const Json* other = findIn(m_project, "tracks", target.at("track"));
				choices.emplace_back(target.dump(),
					(other != nullptr ? other->value("name", std::string()) : std::string("Removed Track")) + ": " +
						item.value("name", std::string("No Parameter")));
			}
			if (Rml::Element* select = element("select[control=" + prefix + "]"))
				widgets::fill(*select, choices, target.is_null() ? "" : target.dump());
			// The slot QC Learn Mode assigns (p. 1009).
			if (Rml::Element* row = element(".quick-control[slot=" + std::to_string(slot) + "]"))
				row->SetClass("selected", m_quickLearning && static_cast<int>(slot) == m_quickLearnSlot);
			// The value control: a drop-down list for a stepped parameter with options, a value field for the others,
			// none for an empty slot. Rebuilt only when its RML changes, so that a field being edited stays.
			std::string rml;
			if (!target.is_null() && item.contains("name"))
			{
				const std::string label = Rml::StringUtilities::EncodeRml(item.at("name").get<std::string>());
				if (!item.at("options").empty())
				{
					rml = R"(<select control=")";
					rml += prefix;
					rml += R"(-value" title=")";
					rml += label;
					rml += R"(">)";
					for (const Json& option : item.at("options"))
					{
						const std::string name = Rml::StringUtilities::EncodeRml(option.get<std::string>());
						rml += R"(<option value=")";
						rml += name;
						rml += item.at("text") == option ? R"(" selected="">)" : R"(">)";
						rml += name;
						rml += "</option>";
					}
					rml += "</select>";
				}
				else
				{
					const double minimum = item.at("minimum").get<double>();
					const double maximum = item.at("maximum").get<double>();
					const bool stepped = item.at("stepped") == true;
					rml = R"(<valuefield control=")";
					rml += prefix;
					rml += R"(-value" min=")";
					rml += widgets::format(static_cast<float>(minimum));
					rml += R"(" max=")";
					rml += widgets::format(static_cast<float>(maximum));
					rml += R"(" default=")";
					rml += widgets::format(static_cast<float>(item.at("default").get<double>()));
					rml += R"(" step=")";
					rml += widgets::format(
						static_cast<float>(stepped ? 1.0 : std::max((maximum - minimum) / 100.0, 0.01)));
					rml += R"(" decimals=")";
					rml += stepped ? "0" : "2";
					rml += R"(" unit=")";
					rml += Rml::StringUtilities::EncodeRml(item.at("unit").get<std::string>());
					rml += R"(" title=")";
					rml += label;
					rml += R"("/>)";
				}
			}
			if (Rml::Element* holder = element(".quick-control-value[slot=" + std::to_string(slot) + "]"))
			{
				if (holder->GetAttribute<Rml::String>("value-rml", "") != rml)
				{
					holder->SetAttribute("value-rml", rml);
					holder->SetInnerRML(rml);
				}
				if (Rml::Element* value = element("[control=" + prefix + "-value]"))
					if (value->GetTagName() == "valuefield")
						setAttribute(*value, "value",
							fieldValue(stepKey(m_stepOwner, m_channel.at("id"), prefix + "-value"),
								widgets::format(static_cast<float>(item.value("value", 0.0)))));
			}
		}
	}

	void Inspector::readQuickPresets()
	{
		m_binding.send("quickControl.presets", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || !m_quickMenu)
					return;
				Rml::Element* menu = m_quickMenu->QuerySelector(".quickcontrols-presets");
				if (menu == nullptr)
					return;
				std::string loads;
				std::string renames;
				std::string removes;
				for (const Json& preset : result.value.at("presets"))
				{
					const std::string name = Rml::StringUtilities::EncodeRml(preset.at("name").get<std::string>());
					for (auto [items, attribute] : {std::pair{&loads, "qc-preset"},
							 std::pair{&renames, "qc-rename-preset"}, std::pair{&removes, "qc-remove-preset"}})
						items->append("<menuitem ")
							.append(attribute)
							.append("=\"")
							.append(name)
							.append("\">")
							.append(name)
							.append("</menuitem>");
				}
				std::string rml = loads + (loads.empty() ? "" : "<menuseparator/>") +
					R"(<menuitem class="quickcontrols-save-preset">Save Preset...</menuitem>)";
				if (!renames.empty())
					rml += R"(<menuitem submenu="rename">Rename<menu>)" + renames +
						R"(</menu></menuitem><menuitem submenu="remove">Remove<menu>)" + removes + "</menu></menuitem>";
				menu->SetInnerRML(rml);
			});
	}

	void Inspector::openQuickTargets(int slot, Rml::Element& list)
	{
		Rml::Element* menu = m_quickTargetMenu.get();
		const Json* tracks = m_project != nullptr && m_project->is_object() ? &m_project->at("tracks") : nullptr;
		if (menu == nullptr || tracks == nullptr || m_track == 0)
			return;
		m_quickTargetSlot = slot;
		const auto item = [](const std::string& name, const Json& target)
		{
			return R"(<menuitem qc-target=")" + Rml::StringUtilities::EncodeRml(target.dump()) + R"(">)" +
				Rml::StringUtilities::EncodeRml(name) + "</menuitem>";
		};
		std::string rml = R"(<menuitem class="qc-no-parameter" qc-target="">No Parameter</menuitem>)";
		for (const Json& parameter : m_quickParameters)
			rml += item(parameter.at("name").get<std::string>(), parameter.at("target"));
		rml += R"(<menuitem submenu="mixer">Mixer<menu>)";
		std::vector<std::pair<uint64_t, uint64_t>> others; // track, channel
		for (const Json& track : *tracks)
			if (const auto id = track.at("id").get<uint64_t>(), channel = track.value("channel", uint64_t{0});
				id != m_track && channel != 0)
			{
				others.emplace_back(id, channel);
				rml += R"(<menuitem submenu="track" qc-track=")" + std::to_string(id) + R"(">)" +
					Rml::StringUtilities::EncodeRml(track.value("name", std::string())) + "<menu/></menuitem>";
			}
		menu->SetInnerRML(rml + "</menu></menuitem>");
		// Each other track's parameters, in its submenu once parameter.list answers.
		for (const auto& [track, channel] : others)
			m_binding.sendQuietly("parameter.list", {{"channel", channel}},
				[this, alive = std::weak_ptr<bool>(m_alive), track = track, item](const engine::Result& result)
				{
					Rml::Element* found = !alive.expired() && result.ok() && m_quickTargetMenu
						? m_quickTargetMenu->QuerySelector("menuitem[qc-track=\"" + std::to_string(track) + "\"] menu")
						: nullptr;
					if (found == nullptr)
						return;
					std::string items;
					for (const Json& parameter : result.value.at("parameters"))
					{
						Json target = parameter.at("target");
						target["track"] = track;
						items += item(parameter.at("name").get<std::string>(), target);
					}
					found->SetInnerRML(items);
				});
		openMenu(*menu, {list.GetAbsoluteLeft(), list.GetAbsoluteTop() + list.GetOffsetHeight()});
	}

	void Inspector::openQuickPresetDialog(const std::string& renaming)
	{
		if (m_quickPresetDialog || !m_root || m_root->GetContext() == nullptr)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("quick-control-preset.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The inspector can't open the dialog {}", path);
			return;
		}
		m_quickRenaming = renaming;
		if (!renaming.empty())
			if (Rml::Element* title = dialog->QuerySelector(".dialog-titlebar"))
				title->SetInnerRML("Rename Preset");
		if (auto* field =
				dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("quick-control-preset-name")))
		{
			field->SetValue(renaming);
			field->Focus();
			field->Select();
		}
		m_quickPresetDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void Inspector::closedQuickPresetDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_quickPresetDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_quickPresetDialog.reset();
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("quick-control-preset-name"));
		if (event.GetParameter<Rml::String>("result", "") != "ok" || field == nullptr)
			return;
		const Rml::String name = field->GetValue();
		if (name.empty())
			return;
		if (!m_quickRenaming.empty())
			m_binding.send("quickControl.renamePreset", {{"name", m_quickRenaming}, {"newName", name}}, whenRefused());
		else if (m_track != 0)
			m_binding.send("quickControl.savePreset", {{"track", m_track}, {"name", name}}, whenRefused());
	}

	void Inspector::changeQuickControl(const std::string& name, Rml::Element& control, const Rml::Event& event)
	{
		// "quickControl-N" assigns a parameter to the slot, "quickControl-N-value" changes its value.
		const std::string prefix = "quickControl-";
		if (name.rfind(prefix, 0) != 0)
			return;
		const std::string rest = name.substr(prefix.size()); // "N" or "N-value"
		const size_t dash = rest.find('-');
		const bool isValue = dash != std::string::npos && rest.substr(dash + 1) == "value";
		const int slot = std::stoi(dash == std::string::npos ? rest : rest.substr(0, dash));
		if (m_track == 0 || !m_channel.is_object())
			return;
		const Json& current =
			static_cast<size_t>(slot) < m_quickControls.size() ? m_quickControls.at(slot) : Json::object();
		if (!isValue)
		{
			// The assignment: the target as its option's value, or none for No Parameter.
			const auto chosen = event.GetParameter<Rml::String>("value", "");
			Json target = Json();
			if (!chosen.empty())
			{
				try
				{
					target = Json::parse(chosen);
				}
				catch (const std::exception&)
				{
					return;
				}
				if (!target.is_object())
					return;
			}
			if (current.value("target", Json()) == target)
				return;
			m_binding.send(
				"quickControl.assign", {{"track", m_track}, {"slot", slot}, {"target", target}}, whenRefused());
			return;
		}
		// The value: an option's name as text for a stepped parameter with options, a number for the others.
		Json parameters = {{"track", m_track}, {"slot", slot}};
		if (control.GetTagName() == "select")
			parameters["text"] = event.GetParameter<Rml::String>("value", "");
		else
			parameters["value"] = event.GetParameter<float>("value", 0.0F);
		// A drag, wheel turns or a held arrow key on the value: one undo step.
		const int gesture = event.GetParameter<int>("gesture", 0);
		const Json step = {{"command", "quickControl.set"}, {"parameters", parameters}};
		sendFieldStep(gesture, stepKey(m_stepOwner, m_channel.at("id"), name), event.GetParameter<float>("value", 0.0F),
			"Change Quick Control", Json::array({step}));
	}

	std::vector<Inspector::QuickLane> Inspector::quickLanes() const
	{
		std::vector<QuickLane> result;
		for (const Json& slot : m_quickControls)
		{
			// A slot that lists no parameter (its track or plugin is gone) has no lane to read or write, and a
			// parameter in two slots has one lane.
			Json target = slot.value("target", Json());
			if (!target.is_object() || !slot.contains("name"))
				continue;
			QuickLane lane{m_track, target, nullptr};
			if (target.contains("track")) // another track's parameter (p. 1012) is on its lane there
			{
				lane.track = target.at("track").get<uint64_t>();
				lane.target.erase("track");
			}
			if (m_project != nullptr)
				for (const Json& each : m_project->at("automation"))
					if (each.at("track") == lane.track && each.at("target") == lane.target)
						lane.lane = &each;
			if (std::none_of(result.begin(), result.end(), [&lane](const QuickLane& other)
					{ return other.track == lane.track && other.target == lane.target; }))
				result.push_back(std::move(lane));
		}
		return result;
	}

	void Inspector::sendQuickAutomation(bool write, bool on)
	{
		// R and W of the Quick Controls section (p. 1007): the assigned parameters' lanes read or write, in one undo
		// step; W adds the lane a parameter lacks, writing, as reading needs points that only a lane can have.
		const char* flag = write ? "write" : "read";
		Json commands = Json::array();
		for (const QuickLane& each : quickLanes())
			if (each.lane != nullptr)
				commands.push_back(
					{{"command", "automationLane.set"}, {"parameters", {{"lane", each.lane->at("id")}, {flag, on}}}});
			else if (write && on)
				commands.push_back({{"command", "automationLane.add"},
					{"parameters", {{"track", each.track}, {"target", each.target}, {"write", true}}}});
		if (!commands.empty())
			m_binding.send("history.transaction",
				{{"description", write ? "Write Automation" : "Read Automation"}, {"commands", std::move(commands)}},
				whenRefused());
	}

	void Inspector::showAutomatedQuickControls()
	{
		// The automation tracks of the slots' parameters that have automation, and volume's always (pp. 1012-1013).
		std::map<uint64_t, std::vector<Json>> shown;
		for (const QuickLane& each : quickLanes())
			if (each.target.at("type") == "volume" || (each.lane != nullptr && !each.lane->at("points").empty()))
				shown[each.track].push_back(each.target);
		if (m_showAutomation)
			for (const auto& [track, targets] : shown)
				m_showAutomation(track, targets);
	}

	void Inspector::learnQuickControl(const Json& touched)
	{
		// Every automation.touched is a touch (parameter.set and channel.set announce each): its parameter goes into
		// the selected slot unless the slot has it already or it just went there, so that a drag assigns once.
		if (!m_quickLearning || m_quickLearnSlot < 0 || m_track == 0 || !touched.is_object())
			return;
		const auto track = touched.value("track", uint64_t{0});
		if (track == 0)
			return;
		Json target = touched.at("target");
		if (track != m_track)
			target["track"] = track;
		const auto slot = static_cast<size_t>(m_quickLearnSlot);
		if (target == m_quickLearned ||
			(slot < m_quickControls.size() && m_quickControls.at(slot).value("target", Json()) == target))
			return;
		m_quickLearned = target;
		m_binding.send(
			"quickControl.assign", {{"track", m_track}, {"slot", m_quickLearnSlot}, {"target", target}}, whenRefused());
	}

	void Inspector::learn(bool on)
	{
		if (on != m_learning)
			m_binding.send("midi.activityListen", {{"on", on}, {"listener", m_stepOwner}});
		if (on && !m_learning)
			m_binding.send("midi.ports", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						readPorts(result.value);
				});
		m_learning = on;
		if (Rml::Element* button = m_root ? m_root->QuerySelector("[control=noteExpression-learn]") : nullptr;
			button != nullptr && !on)
			button->RemoveAttribute("checked");
	}

	void Inspector::readPorts(const Json& ports)
	{
		m_notInAllInputs.clear();
		m_inputPorts.clear();
		m_outputPorts.clear();
		for (const Json& port : ports.value("ports", Json::array()))
		{
			const std::string backend = port.value("backend", std::string());
			const std::string id = port.value("id", std::string());
			if (!port.value("input", false))
			{
				if (port.value("visible", true) && port.value("present", true))
					m_outputPorts.emplace_back(backend + "/out/" += id, port.value("showAs", id));
				continue;
			}
			if (!port.value("inAllInputs", true))
				m_notInAllInputs.insert(backend + " " += id);
			if (port.value("visible", true))
				m_inputPorts.emplace_back(backend + "/in/" += id, port.value("showAs", id));
		}
		m_stale = true;
	}

	void Inspector::addOutputPorts(Options& choices, const std::string& selected) const
	{
		choices.insert(choices.end(), m_outputPorts.begin(), m_outputPorts.end());
		if (!selected.empty() &&
			std::none_of(choices.begin(), choices.end(), [&](const auto& choice) { return choice.first == selected; }))
			choices.emplace_back(selected, selected + " (unavailable)");
	}

	void Inspector::changeMidiOutput(const std::string& value)
	{
		Json parameters = {{"output", 0}, {"midiPort", ""}};
		if (value.rfind("device:", 0) == 0)
		{
			parameters["device"] = value.substr(7);
		}
		else if (value.find("/out/") != std::string::npos)
		{
			parameters["midiPort"] = value;
		}
		else
		{
			parameters["output"] = std::strtoull(value.c_str(), nullptr, 10);
			if (parameters.at("output") == 0)
				parameters["device"] = ""; // Not Connected also leaves the device's output.
		}
		Json commands = Json::array();
		if (m_shiftAlt)
			for (const uint64_t id : m_selected)
				if (const Json* track = findIn(m_project, "tracks", id);
					track != nullptr && track->at("type") == "midi")
				{
					Json change = parameters;
					change["channel"] = track->at("channel");
					commands.push_back({{"command", "channel.set"}, {"parameters", std::move(change)}});
				}
		if (!m_shiftAlt)
		{
			bool same = true;
			for (const auto& [key, field] : parameters.items())
				same = same && m_channel.value(key, Json()) == field;
			if (same)
				return;
		}
		sendChannelChoice(std::move(parameters), std::move(commands));
	}

	void Inspector::readProcessors()
	{
		m_binding.send("processor.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_processors = result.value.at("processors");
				m_stale = true;
				m_refillEffectMenu = true; // an open selector lists the entries again
			});
	}

	void Inspector::showMidiEffects(const std::string& section, const Json& rack)
	{
		Rml::Element* root = m_root->QuerySelector("[section=" + section + "]");
		if (root == nullptr)
			return;
		const bool sends = section == "midiSends";
		const auto element = [root](const std::string& selector) { return root->QuerySelector(selector); };
		if (Rml::Element* bypass = element("button[control=" + section + "-bypass]"))
			checked(*bypass, rack.at("bypass").get<bool>());
		if (Rml::Element* pre = element("button[control=midiSends-pre]"))
			checked(*pre, rack.value("pre", false));
		const int divider = rack.value("divider", 0);
		if (Rml::Element* select = element("select[control=midiInserts-divider]"))
			widgets::fill(*select,
				{{"0", "Above Slot 1"}, {"1", "Below Slot 1"}, {"2", "Below Slot 2"}, {"3", "Below Slot 3"},
					{"4", "Below Slot 4"}},
				std::to_string(divider));
		if (!sends && m_dividerTo < 0)
			showDivider(divider);
		Options effects = {{"", "No Effect"}};
		for (const Json& effect : m_midiEffects)
			effects.emplace_back(effect.at("id").get<std::string>(), effect.at("name").get<std::string>());
		// A send plays to the track's own output or to another instrument track (p. 1106).
		Options outputs = {{"0", "Track Output"}};
		for (const Json& track : m_project->at("tracks"))
			if ((track.at("type") == "instrument" || track.at("type") == "rackInstrument") &&
				track.at("channel") != m_channel.at("id"))
				outputs.emplace_back(
					std::to_string(track.at("channel").get<uint64_t>()), track.at("name").get<std::string>());
		const Json& slots = rack.at("slots");
		for (size_t index = 0; index < slots.size(); ++index)
		{
			const Json& slot = slots[index];
			const std::string name = section + "-" + std::to_string(index);
			Rml::Element* box = element(".midi-effect-slot[slot=" + std::to_string(index) + "]");
			if (box == nullptr)
				continue;
			const std::string id = slot.at("effect").get<std::string>();
			setClass(*box, "empty", id.empty());
			setClass(*box, "off", !slot.at("on").get<bool>());
			setClass(*box, "recorded", !sends && static_cast<int>(index) < divider);
			if (Rml::Element* select = box->QuerySelector("select[control=" + name + "-effect]"))
				widgets::fill(*select, effects, id);
			if (Rml::Element* on = box->QuerySelector("button[control=" + name + "-on]"))
				checked(*on, slot.at("on").get<bool>());
			if (Rml::Element* output = box->QuerySelector("select[control=" + name + "-output]"))
			{
				const Json value = slot.value("output", Json(0));
				Options choices = outputs;
				addOutputPorts(choices, value.is_string() ? value.get<std::string>() : std::string());
				widgets::fill(*output, choices, value.is_string() ? value.get<std::string>() : value.dump());
			}
			if (Rml::Element* row = box->QuerySelector("[row=output]"))
				setClass(*row, "unavailable", id.empty());
			// The control panel of the slot's effect, made again when the effect changes.
			Rml::Element* panel = box->QuerySelector(".midi-effect-panel");
			const auto info = std::find_if(m_midiEffects.begin(), m_midiEffects.end(),
				[&id](const Json& effect) { return effect.at("id") == id; });
			if (panel == nullptr)
				continue;
			if (panel->GetAttribute<Rml::String>("effect", "") != id || panel->GetNumChildren() == 0)
			{
				panel->SetInnerRML(info != m_midiEffects.end() ? midiEffectPanelRml(name, *info) : std::string());
				panel->SetAttribute("effect", id);
				Rml::ElementList controls;
				panel->QuerySelectorAll(controls, "[control]");
				for (Rml::Element* control : controls)
					control->SetAttribute("contextmenu", "inspector-insert-menu");
			}
			if (info == m_midiEffects.end())
				continue;
			for (const Json& parameter : info->at("parameters"))
			{
				const std::string key = parameter.at("key").get<std::string>();
				std::string control = name;
				control += "-parameter-";
				control += key;
				const Json value = slot.at("parameters").value(key, parameter.at("default"));
				if (Rml::Element* select = panel->QuerySelector("select[control=" + control + "]"))
				{
					Options options;
					const Json& names = parameter.at("options");
					for (size_t option = 0; option < names.size(); ++option)
						options.emplace_back(std::to_string(option), names[option].get<std::string>());
					widgets::fill(*select, options, std::to_string(std::lround(value.get<double>())));
				}
				else if (Rml::Element* field = panel->QuerySelector("valuefield[control=" + control + "]"))
				{
					setAttribute(*field, "value",
						fieldValue(
							stepKey(m_stepOwner, m_channel.at("id"), control), widgets::format(value.get<float>())));
				}
			}
		}
	}

	void Inspector::changeMidiEffect(const std::string& control, const Rml::Event& event)
	{
		const std::vector<std::string> path = midiEffectPath(control);
		const std::string& section = path[0];
		const Json current = m_channel.value(section, Json());
		if (!current.is_object() || path.size() < 2)
			return;
		Json rack = Json::object();
		if (path[1] == "bypass" || path[1] == "pre")
		{
			const bool on = event.GetParameter<bool>("value", false);
			if (current.at(path[1]) == on)
				return;
			rack[path[1]] = on;
		}
		else if (path[1] == "divider")
		{
			const auto divider =
				static_cast<int>(std::strtol(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10));
			if (current.at("divider") == divider)
				return;
			rack["divider"] = divider;
		}
		else if (path.size() >= 3)
		{
			// The slot changes only the field given, channel.set keeps the rest: the slots before it are empty objects.
			const auto index = static_cast<size_t>(std::strtoul(path[1].c_str(), nullptr, 10));
			if (index >= current.at("slots").size())
				return;
			const Json& slot = current.at("slots")[index];
			Json changed = Json::object();
			const std::string& field = path[2];
			if (field == "on")
			{
				const bool on = event.GetParameter<bool>("value", false);
				if (slot.at("on") == on)
					return;
				changed["on"] = on;
			}
			else if (field == "effect")
			{
				const auto effect = event.GetParameter<Rml::String>("value", "");
				if (slot.at("effect") == effect)
					return;
				changed["effect"] = effect;
				changed["on"] = true; // a chosen effect is active, its control panel open (p. 1105)
				if (Rml::Element* box =
						m_root->QuerySelector("[section=" + section + "] .midi-effect-slot[slot=" + path[1] + "]"))
					setClass(*box, "open", !effect.empty());
			}
			else if (field == "output")
			{
				const auto value = event.GetParameter<Rml::String>("value", "0");
				const Json output = value.find("/out/") != std::string::npos
					? Json(value)
					: Json(std::strtoull(value.c_str(), nullptr, 10));
				if (slot.value("output", Json(0)) == output)
					return;
				changed["output"] = output;
			}
			else if (field == "parameter" && path.size() == 4)
			{
				const bool select =
					event.GetTargetElement() != nullptr && event.GetTargetElement()->GetTagName() == "select";
				const double value = select
					? std::strtod(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr)
					: static_cast<double>(event.GetParameter<float>("value", 0.0F));
				const int gesture = event.GetParameter<int>("gesture", 0);
				if (gesture == 0 && slot.at("parameters").contains(path[3]) &&
					std::abs(slot.at("parameters").at(path[3]).get<double>() - value) < 1e-6)
					return;
				Json slots = Json::array();
				for (size_t i = 0; i < index; ++i)
					slots.push_back(Json::object());
				slots.push_back({{"parameters", {{path[3], value}}}});
				// A drag, wheel turns or a held arrow key: one undo step.
				const Json channel = m_channel.at("id");
				const Json step = {{"command", "channel.set"},
					{"parameters", {{"channel", channel}, {section, {{"slots", std::move(slots)}}}}}};
				sendFieldStep(gesture, stepKey(m_stepOwner, channel, control), static_cast<float>(value),
					"Change MIDI Effect", Json::array({step}));
				return;
			}
			else
			{
				return;
			}
			Json slots = Json::array();
			for (size_t i = 0; i < index; ++i)
				slots.push_back(Json::object());
			slots.push_back(std::move(changed));
			rack["slots"] = std::move(slots);
		}
		else
		{
			return;
		}
		sendChannel({{section, std::move(rack)}});
	}

	void Inspector::showInserts(const Json& channel)
	{
		Rml::Element* section = m_root->QuerySelector("[section=inserts]");
		if (section == nullptr)
			return;
		const auto element = [section](const std::string& selector) { return section->QuerySelector(selector); };
		const Json& slotIds = channel.value("slots", Json::array());
		// The mono tracks a slot's split output may go to (#638), asked once for all the slots.
		const widgets::Options destinations =
			m_project != nullptr ? splitDestinations(*m_project, channel.at("id").get<uint64_t>()) : widgets::Options();
		for (size_t index = 0; index < engine::g_maxSlots; ++index)
		{
			const std::string name = "inserts-" + std::to_string(index);
			Rml::Element* box = element(".insert[slot=" + std::to_string(index) + "]");
			if (box == nullptr)
				continue;
			const Json* slot = index < slotIds.size() ? findIn(m_project, "slots", slotIds.at(index)) : nullptr;
			const bool loaded = slot != nullptr;
			setClass(*box, "empty", !loaded);
			setClass(*box, "bypassed", loaded && slot->at("bypass") == true);
			setClass(*box, "inactive", loaded && slot->at("active") == false);
			setClass(*box, "open", loaded && m_openPanels.count(slot->at("id").get<uint64_t>()) != 0);
			const bool split = loaded && slot->contains("split");
			setClass(*box, "split", split);
			if (Rml::Element* nameButton = box->QuerySelector(".insert-name"))
				nameButton->SetInnerRML(loaded ? Rml::StringUtilities::EncodeRml(slot->at("name").get<std::string>())
											   : std::to_string(index + 1));
			if (Rml::Element* bypass = box->QuerySelector("button[control=" + name + "-bypass]"))
				checked(*bypass, loaded && slot->at("bypass") == true);
			if (Rml::Element* active = box->QuerySelector("button[control=" + name + "-active]"))
				checked(*active, !loaded || slot->at("active") != false);
			if (Rml::Element* edit = box->QuerySelector(".insert-edit"))
				setClass(*edit, "unavailable", !loaded);
			// The split row (#638): hidden while the slot is empty; while the split is off, its lists are disabled and
			// show the destinations they would get.
			if (Rml::Element* splitRow = box->QuerySelector(".insert-split"))
			{
				setClass(*splitRow, "unavailable", !loaded);
				if (Rml::Element* on = box->QuerySelector("button[control=" + name + "-split]"))
					checked(*on, split);
				if (loaded)
				{
					std::string leftValue;
					std::string rightValue;
					if (split)
					{
						leftValue = slot->at("split").at("left").dump();
						rightValue = slot->at("split").at("right").dump();
					}
					else if (!destinations.empty())
					{
						leftValue = destinations.front().first;
						rightValue = destinations.size() > 1 ? destinations.at(1).first : destinations.front().first;
					}
					for (const bool left : {true, false})
					{
						const std::string side = left ? "left" : "right";
						std::string splitControl = name + "-split-";
						splitControl += side;
						if (Rml::Element* select = box->QuerySelector("select[control=" + splitControl + "]"))
						{
							widgets::fill(*select, destinations, left ? leftValue : rightValue);
							if (split)
								select->RemoveAttribute("disabled");
							else
								select->SetAttribute("disabled", "");
						}
					}
				}
			}
			// The control panel of the slot's plugin, made again when the plugin changes (p. 563).
			Rml::Element* panel = box->QuerySelector(".insert-panel");
			if (panel == nullptr)
				continue;
			const std::string pluginId = loaded ? slot->at("plugin").get<std::string>() : std::string();
			const Json* plugin = loaded ? builtinEffect(m_processors, pluginId) : nullptr;
			if (panel->GetAttribute<Rml::String>("plugin", "") != pluginId || panel->GetNumChildren() == 0)
			{
				panel->SetInnerRML(plugin != nullptr ? insertPanelRml(name, *plugin) : std::string());
				panel->SetAttribute("plugin", pluginId);
				Rml::ElementList controls;
				panel->QuerySelectorAll(controls, "[control]");
				for (Rml::Element* control : controls)
					control->SetAttribute("contextmenu", "inspector-insert-menu");
			}
			if (plugin == nullptr)
				continue;
			for (const Json& parameter : plugin->at("parameters"))
			{
				const std::string id = parameter.at("id").dump();
				std::string control = name;
				control += "-parameter-";
				control += id;
				double value = parameter.at("default").get<double>();
				if (loaded)
					for (const Json& set : slot->at("parameters"))
						if (set.at("parameter") == parameter.at("id"))
							value = set.at("value").get<double>();
				if (Rml::Element* select = panel->QuerySelector("select[control=" + control + "]"))
				{
					Options options;
					const Json& names = parameter.at("options");
					for (size_t option = 0; option < names.size(); ++option)
						options.emplace_back(std::to_string(option), names[option].get<std::string>());
					widgets::fill(*select, options, std::to_string(std::lround(value)));
				}
				else if (Rml::Element* field = panel->QuerySelector("valuefield[control=" + control + "]"))
				{
					setAttribute(*field, "value",
						fieldValue(stepKey(m_stepOwner, channel.at("id"), control),
							widgets::format(static_cast<float>(value))));
				}
			}
		}
	}

	void Inspector::changeInsert(const std::string& control, const Rml::Event& event)
	{
		// "inserts-<slot>-<field>", or "inserts-<slot>-parameter-<id>" for a parameter of the slot's plugin.
		const std::vector<std::string> path = midiEffectPath(control);
		if (path.size() < 3 || path[0] != "inserts" || !m_channel.is_object())
			return;
		const size_t index = std::strtoul(path[1].c_str(), nullptr, 10);
		const Json& slotIds = m_channel.value("slots", Json::array());
		if (index >= slotIds.size())
			return;
		const Json slot = slotIds.at(index);
		const std::string& field = path[2];
		if (field == "bypass" || field == "active")
		{
			const bool on = event.GetParameter<bool>("value", false);
			const Json* current = findIn(m_project, "slots", slot);
			if (current == nullptr || (current->at(field) == on))
				return;
			m_binding.send("plugin.set", {{"slot", slot}, {field, on}}, whenRefused());
			return;
		}
		// The split (#638): the switch sends split with the two mono destinations, null turns it off, and a
		// destination list changes its side and keeps the other. The lists' own values give the destinations,
		// since the project read may lag behind what they already show.
		if (field == "split")
		{
			const Json* current = findIn(m_project, "slots", slot);
			const std::string base = path[0] + "-" + path[1];
			const auto selectValue = [this, &base](const char* side) -> std::string
			{
				std::string splitControl = base + "-split-";
				splitControl += side;
				if (Rml::Element* select = m_root->QuerySelector("select[control=" + splitControl + "]"))
					if (const auto* form = rmlui_dynamic_cast<const Rml::ElementFormControlSelect*>(select))
						return form->GetValue();
				return {};
			};
			if (path.size() == 3)
			{
				if (!event.GetParameter<bool>("value", false))
				{
					m_binding.send("plugin.set", {{"slot", slot}, {"split", nullptr}}, whenRefused());
					return;
				}
				// Turning it on: the destinations the lists show, which the defaults fill while it was off.
				std::string left = selectValue("left");
				std::string right = selectValue("right");
				if (left.empty() || right.empty())
				{
					const widgets::Options destinations = m_project != nullptr
						? splitDestinations(*m_project, m_channel.at("id").get<uint64_t>())
						: widgets::Options();
					if (destinations.empty())
					{
						m_stale = true; // no mono track to route to: leave the switch off
						return;
					}
					if (left.empty())
						left = destinations.front().first;
					if (right.empty())
						right = destinations.size() > 1 ? destinations.at(1).first : destinations.front().first;
				}
				m_binding.send("plugin.set",
					{{"slot", slot}, {"split", {{"left", std::stoull(left)}, {"right", std::stoull(right)}}}},
					whenRefused());
				return;
			}
			if (path.size() == 4 && (path[3] == "left" || path[3] == "right"))
			{
				const char* otherSide = path[3] == "left" ? "right" : "left";
				std::string other = selectValue(otherSide);
				if (other.empty() && current != nullptr && current->contains("split"))
					other = current->at("split").at(otherSide).dump();
				if (other.empty())
					return;
				Json split = Json::object();
				split[path[3]] = std::stoull(event.GetParameter<Rml::String>("value", "0"));
				split[otherSide] = std::stoull(other);
				m_binding.send("plugin.set", {{"slot", slot}, {"split", std::move(split)}}, whenRefused());
			}
			return;
		}
		if (field != "parameter" || path.size() != 4)
			return;
		const auto parameter = static_cast<uint32_t>(std::strtoul(path[3].c_str(), nullptr, 10));
		const bool select = event.GetTargetElement() != nullptr && event.GetTargetElement()->GetTagName() == "select";
		const double value = select ? std::strtod(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr)
									: static_cast<double>(event.GetParameter<float>("value", 0.0F));
		const Json* current = findIn(m_project, "slots", slot);
		if (current == nullptr)
			return;
		for (const Json& set : current->at("parameters"))
			if (set.at("parameter") == parameter && std::abs(set.at("value").get<double>() - value) < 1e-6 &&
				event.GetParameter<int>("gesture", 0) == 0)
				return;
		const Json channelId = m_channel.at("id");
		const Json step = {{"command", "parameter.set"},
			{"parameters",
				{{"channel", channelId}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}},
					{"value", value}}}};
		// A drag, wheel turns or a held arrow key: one undo step.
		sendFieldStep(event.GetParameter<int>("gesture", 0), stepKey(m_stepOwner, channelId, control),
			static_cast<float>(value), "Change Effect Parameter", Json::array({step}));
	}

	void Inspector::openEffectMenu(Rml::Element& name)
	{
		// The slot the name button is in: the selector inserts into it.
		const Rml::Element* box = name.Closest(".insert");
		if (box == nullptr || m_effectMenu == nullptr)
			return;
		m_effectMenuSlot = box->GetAttribute<int>("slot", -1);
		fillEffectMenu();
		openMenu(*m_effectMenu.get(), {name.GetAbsoluteLeft(), name.GetAbsoluteTop() + name.GetOffsetHeight()});
	}

	void Inspector::fillEffectMenu()
	{
		if (m_effectMenu == nullptr)
			return;
		std::string rml = R"(<input type="text" class="insert-search" placeholder="Search"/>)";
		// A loaded slot's selector offers No Effect at its top, which removes the slot's effect (p. 548).
		if (m_channel.is_object())
		{
			const Json& slotIds = m_channel.value("slots", Json::array());
			if (m_effectMenuSlot >= 0 && static_cast<size_t>(m_effectMenuSlot) < slotIds.size())
				rml += R"(<menuitem class="no-effect">No Effect</menuitem><menuseparator/>)";
		}
		// The favorites first, under their own header, then all the effects the build has.
		std::vector<const Json*> favorites;
		for (const Json& plugin : m_effectFavorites)
			if (const Json* effect = builtinEffect(m_processors, plugin.get<std::string>()))
				if (effect->value("offered", true)) // the selector offers only what the plugin manager offers
					favorites.push_back(effect);
		if (!favorites.empty())
		{
			rml += R"(<menuitem class="effect-header" disabled>Favorites</menuitem>)";
			for (const Json* effect : favorites)
				rml += R"(<menuitem class="favorite" effect="builtin:)" +
					Rml::StringUtilities::EncodeRml(effect->at("id").get<std::string>()) + R"(">)" +
					Rml::StringUtilities::EncodeRml(effect->at("name").get<std::string>()) +
					R"(<svg class="icon effect-favorite" src="../icons/effect-favorite.svg"/></menuitem>)";
			rml += "<menuseparator/>";
		}
		for (const Json& effect : m_processors)
		{
			if (effect.at("instrument") == true || !effect.value("offered", true))
				continue; // not an effect, or the plugin manager doesn't offer it
			const bool favorite = std::any_of(favorites.begin(), favorites.end(),
				[&effect](const Json* each) { return each->at("id") == effect.at("id"); });
			if (favorite) // listed under Favorites above
				continue;
			rml += R"(<menuitem effect="builtin:)" +
				Rml::StringUtilities::EncodeRml(effect.at("id").get<std::string>()) + R"(">)" +
				Rml::StringUtilities::EncodeRml(effect.at("name").get<std::string>()) +
				R"(<svg class="icon effect-favorite" src="../icons/effect-favorite.svg"/></menuitem>)";
		}
		m_effectMenu->SetInnerRML(rml);
	}

	void Inspector::effectMenuClick(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || m_effectMenu == nullptr)
			return;
		// A star marks or unmarks a favorite, without choosing the effect: the menu stays open.
		if (const Rml::Element* star =
				target->IsClassSet("effect-favorite") ? target : target->Closest(".effect-favorite");
			star != nullptr)
		{
			const Rml::Element* item = star->Closest("menuitem");
			if (item == nullptr)
				return;
			const auto plugin = item->GetAttribute<Rml::String>("effect", "");
			Json favorites = m_effectFavorites;
			const auto found = std::find(favorites.begin(), favorites.end(), plugin);
			if (found != favorites.end())
				favorites.erase(found);
			else
				favorites.push_back(plugin);
			m_effectFavorites = favorites;
			m_effectFavoritesSent = favorites;
			m_binding.send("settings.set", {{"key", "ui.effectFavorites"}, {"value", std::move(favorites)}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
				{
					if (!alive.expired())
						m_effectFavoritesSent.reset(); // its event, if any, came before this answer
				});
			// The star and the Favorites header change: the menu is filled again on the next update, not now,
			// while the click's target is still being dispatched.
			m_refillEffectMenu = true;
			m_stale = true;
			event.StopPropagation();
			return;
		}
		// No Effect removes the loaded slot's effect (p. 548).
		if (const Rml::Element* none = target->IsClassSet("no-effect") ? target : target->Closest("menuitem.no-effect");
			none != nullptr)
		{
			if (m_effectMenuSlot < 0 || !m_channel.is_object())
				return;
			const Json& slotIds = m_channel.value("slots", Json::array());
			if (static_cast<size_t>(m_effectMenuSlot) >= slotIds.size())
				return;
			m_binding.send("plugin.remove", {{"slot", slotIds.at(m_effectMenuSlot)}}, whenRefused());
			return;
		}
		// An effect chosen goes into the slot the selector opened for (p. 544).
		const Rml::Element* item = target->HasAttribute("effect") ? target : target->Closest("menuitem[effect]");
		if (item == nullptr || m_effectMenuSlot < 0 || !m_channel.is_object())
			return;
		const Json& slotIds = m_channel.value("slots", Json::array());
		const auto plugin = item->GetAttribute<Rml::String>("effect", "");
		const Json channelId = m_channel.at("id");
		if (static_cast<size_t>(m_effectMenuSlot) < slotIds.size())
		{
			// The slot is loaded: the chosen effect replaces its effect, as one undo step (p. 548).
			const Json commands = Json::array(
				{Json{{"command", "plugin.remove"}, {"parameters", {{"slot", slotIds.at(m_effectMenuSlot)}}}},
					Json{{"command", "plugin.insert"},
						{"parameters", {{"channel", channelId}, {"plugin", plugin}, {"index", m_effectMenuSlot}}}}});
			m_binding.send("history.transaction", {{"description", "Replace Insert Effect"}, {"commands", commands}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (!result.ok())
					{
						m_stale = true; // a refused answer is not ignored: show the engine's state again
						return;
					}
					// The control panel of the new effect opens (p. 563).
					m_openPanels.insert(result.value.at("results").at(1).at("slot").at("id").get<uint64_t>());
				});
			return;
		}
		// The row is empty and past the last plugin: the effect goes at the end of the packed slot list, which
		// is plugin.insert's default index (the engine refuses the row's own index).
		m_binding.send("plugin.insert", {{"channel", channelId}, {"plugin", plugin}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
				{
					m_stale = true; // a refused answer is not ignored: show the engine's state again
					return;
				}
				// The control panel of the new effect opens (p. 563).
				m_openPanels.insert(result.value.at("slot").at("id").get<uint64_t>());
			});
	}

	void Inspector::menuParameter(const Rml::Element& target, bool loaded)
	{
		// The plugin parameter whose control in the slot's panel was right-clicked, for Add to Quick Controls (p.
		// 1009).
		m_menuParameter = Json();
		std::string name;
		const Rml::Element* control = target.HasAttribute("control") ? &target : target.Closest("[control]");
		const std::vector<std::string> path = control != nullptr
			? midiEffectPath(control->GetAttribute<Rml::String>("control", ""))
			: std::vector<std::string>();
		if (loaded && path.size() == 4 && path[0] == "inserts" && path[2] == "parameter")
		{
			const Json slot = m_channel.at("slots").at(m_menuSlot);
			const auto id = static_cast<uint32_t>(std::strtoul(path[3].c_str(), nullptr, 10));
			const Json* current = findIn(m_project, "slots", slot);
			if (const Json* plugin = current != nullptr
					? builtinEffect(m_processors, current->at("plugin").get<std::string>())
					: nullptr)
				for (const Json& parameter : plugin->at("parameters"))
					if (parameter.at("id") == id)
					{
						name = parameter.at("name").get<std::string>();
						m_menuParameter = {{"type", "plugin"}, {"slot", slot}, {"parameter", id}};
					}
		}
		// Or a MIDI effect's, in a MIDI insert or send slot's panel ("midiSends-1-parameter-rate"): its target names
		// the slot as number, the sends after the 4 inserts.
		const bool sends = !path.empty() && path[0] == "midiSends";
		if (path.size() == 4 && (sends || path[0] == "midiInserts") && path[2] == "parameter")
		{
			const auto index = std::strtoul(path[1].c_str(), nullptr, 10);
			const Json slots = m_channel.is_object() ? m_channel.at(path[0]).at("slots") : Json::array();
			const std::string effect = index < slots.size() ? slots.at(index).value("effect", std::string()) : "";
			for (const Json& info : m_midiEffects)
				if (info.at("id") == effect)
					for (const Json& parameter : info.at("parameters"))
						if (parameter.at("key") == path[3])
						{
							name = parameter.at("name").get<std::string>();
							m_menuParameter = {{"type", "midiEffect"},
								{"number", index + (sends ? engine::midi::g_effectSlots : 0)},
								{"parameter", parameter.at("id")}};
						}
		}
		const std::string quoted =
			name.empty() ? std::string(" ") : " \"" + Rml::StringUtilities::EncodeRml(name) + "\" ";
		for (const auto& [item, label] : {std::make_pair(".insert-menu-add-qc", "Add" + quoted + "to Quick Controls"),
				 std::make_pair(".insert-menu-qc-slot", "Add" + quoted + "to Quick Controls Slot")})
			if (Rml::Element* found = m_insertMenu->QuerySelector(item))
			{
				if (Rml::Element* text = found->QuerySelector(".qc-label"))
					text->SetInnerRML(label);
				if (m_menuParameter.is_null())
					found->SetAttribute("disabled", "");
				else
					found->RemoveAttribute("disabled");
			}
	}

	void Inspector::assignMenuParameter(int slot)
	{
		// Into the slot given, or the next empty one (-1): none when all 8 are taken.
		if (m_menuParameter.is_null() || m_track == 0)
			return;
		for (size_t each = 0; slot < 0 && each < m_quickControls.size(); ++each)
			if (m_quickControls.at(each).value("target", Json()).is_null())
				slot = static_cast<int>(each);
		if (slot >= 0)
			m_binding.send("quickControl.assign", {{"track", m_track}, {"slot", slot}, {"target", m_menuParameter}},
				whenRefused());
	}

	void Inspector::insertMenuClick(Rml::Element& target)
	{
		if (target.IsClassSet("insert-menu-add-qc") || target.Closest(".insert-menu-add-qc") != nullptr)
		{
			assignMenuParameter(-1);
			return;
		}
		if (m_insertMenu == nullptr || m_menuSlot < 0)
			return;
		if (target.IsClassSet("insert-menu-select"))
		{
			if (Rml::Element* box = m_root->QuerySelector(
					".inspector [section=inserts] .insert[slot=" + std::to_string(m_menuSlot) + "] .insert-name");
				box != nullptr)
				openEffectMenu(*box);
			return;
		}
		if (!target.IsClassSet("insert-menu-remove") || !m_channel.is_object())
			return;
		const Json& slotIds = m_channel.value("slots", Json::array());
		if (static_cast<size_t>(m_menuSlot) >= slotIds.size())
			return;
		m_binding.send("plugin.remove", {{"slot", slotIds.at(m_menuSlot)}}, whenRefused());
	}

	namespace
	{
		// The Current Arranger Chain row an element is or is in: Closest starts at the parent.
		Rml::Element* stepRow(Rml::Element& element)
		{
			const char* const selector = ".inspector-arranger-steps .arranger-row";
			return element.Matches(selector) ? &element : element.Closest(selector);
		}

		// An Arranger Events row.
		constexpr const char* g_eventRow = ".inspector-arranger-events .arranger-row";
	}

	void Inspector::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetType() == g_arrangerDrop)
		{
			dropOnChain(event);
			return;
		}
		if (m_quickPresetDialog && event.GetCurrentElement() == m_quickPresetDialog.get())
		{
			closedQuickPresetDialog(event);
			return;
		}
		// The capture phase of a click: only a Ctrl+click on a quick control slot's assignment list, which opens the
		// selector of all automatable parameters instead of the list (p. 1012).
		if (event.GetId() == Rml::EventId::Click && event.GetPhase() == Rml::EventPhase::Capture)
		{
			Rml::Element* list = target->GetTagName() == "select" ? target : target->Closest("select");
			const std::string control = list != nullptr ? list->GetAttribute<Rml::String>("control", "") : "";
			if (control.rfind("quickControl-", 0) != 0 || control.find("-value") != std::string::npos)
				return;
			const int slot = std::stoi(control.substr(std::string("quickControl-").size()));
			if (event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0)
			{
				event.StopPropagation();
				openQuickTargets(slot, *list);
			}
			else if (m_quickLearning)
			{
				// QC Learn Mode (p. 1009): a click selects the slot that the next control moved goes into.
				event.StopPropagation();
				m_quickLearnSlot = slot;
				m_quickLearned = Json();
				m_stale = true; // the slot shows selected
			}
			return;
		}
		if (event.GetId() == Rml::EventId::Mousedown || event.GetId() == Rml::EventId::Keydown)
			m_shiftAlt = event.GetParameter("shift_key", false) && event.GetParameter("alt_key", false);
		switch (event.GetId())
		{
		case Rml::EventId::Mousemove:
			showStepPointer(event);
			break;
		case Rml::EventId::Mousedown:
			// Reselecting the current port sends no Change event, but Shift+Alt must still route the other tracks.
			if (m_shiftAlt && event.GetParameter<int>("button", 0) == 0)
				if (const Rml::Element* option = target->GetTagName() == "option" ? target : target->Closest("option");
					option != nullptr && option->HasAttribute("selected") &&
					option->Closest("select[control=output]") != nullptr)
					if (const Json* track = findIn(m_project, "tracks", m_track);
						track != nullptr && track->at("type") == "midi")
						changeMidiOutput(option->GetAttribute<Rml::String>("value", "0"));
			m_soloHold.pressed(target);
			// A press on a step or an arranger event, not on its buttons or repeat mode, may drag it into the chain
			// list: the document tells of the release wherever it is.
			m_stepPressed.reset();
			m_eventPressed.reset();
			if (event.GetParameter<int>("button", 0) == 0 && target->GetTagName() != "button" &&
				target->GetTagName() != "select" && target->Closest("select") == nullptr)
			{
				if (const Rml::Element* row = stepRow(*target))
					m_stepPressed = row->GetAttribute<int>("step", -1);
				else if (const Rml::Element* item = target->Matches(g_eventRow) ? target : target->Closest(g_eventRow))
					m_eventPressed = std::strtoull(item->GetAttribute<Rml::String>("event", "0").c_str(), nullptr, 10);
				if (Rml::ElementDocument* document = m_root->GetOwnerDocument();
					document != nullptr && (m_stepPressed || m_eventPressed))
				{
					document->RemoveEventListener(Rml::EventId::Mouseup, this); // a press without its release
					document->AddEventListener(Rml::EventId::Mouseup, this);
				}
			}
			// A right click in the Current Arranger Chain list touches the step it is on, for Remove Touched.
			if (event.GetParameter<int>("button", 0) == 1)
			{
				if (const Rml::Element* row =
						target->IsClassSet("audio-send") ? target : target->Closest(".audio-send");
					row != nullptr && m_sendMenu && m_channel.is_object())
				{
					m_sendNumber = row->GetAttribute<int>("send", 0);
					m_sendChannel = m_channel.at("id").get<uint64_t>();
					m_sendTracks = m_selected;
					if (m_sendNumber >= 1 && m_sendNumber <= 8)
					{
						const bool pre = m_channel.at("sends").at(m_sendNumber - 1).at("preFader").get<bool>();
						m_sendPre = fieldValue(stepKey(m_stepOwner, m_sendChannel,
												   "send-" + std::to_string(m_sendNumber) + "-preFader"),
										pre ? "1" : "0") != "1";
						if (Rml::Element* item = m_sendMenu->QuerySelector(".send-pre"))
							item->SetInnerRML(m_sendPre ? "Move to Pre-Fader" : "Move to Post-Fader");
						if (Rml::Element* item = m_sendMenu->QuerySelector(".send-add-effect"))
						{
							if (m_addEffectTrack)
								item->RemoveAttribute("disabled");
							else
								item->SetAttribute("disabled", "");
						}
					}
				}
				const Rml::Element* row = stepRow(*target);
				m_touchedStep = row != nullptr ? row->GetAttribute<int>("step", -1) : -1;
				if (Rml::Element* menu = m_stepMenu.get())
					for (const auto& [item, off] : {std::make_pair(".arranger-remove-touched", m_touchedStep < 0),
							 std::make_pair(".arranger-remove-selected", m_selectedSteps.empty())})
						if (Rml::Element* found = menu->QuerySelector(item))
						{
							if (off)
								found->SetAttribute("disabled", "");
							else
								found->RemoveAttribute("disabled");
						}
				// A right click on an insert slot: its context menu's items act on that slot. On a MIDI effect's panel
				// the same menu only adds the parameter to the quick controls (p. 1009).
				const Rml::Element* box = target->IsClassSet("insert") ? target : target->Closest(".insert");
				const bool midiEffect = box == nullptr && target->Closest(".midi-effect-panel") != nullptr;
				if ((box != nullptr || midiEffect) && m_insertMenu.get() != nullptr)
				{
					m_menuSlot = box != nullptr ? box->GetAttribute<int>("slot", -1) : -1;
					const bool loaded = m_menuSlot >= 0 &&
						static_cast<size_t>(m_menuSlot) < m_channel.value("slots", Json::array()).size();
					menuParameter(*target, loaded);
					for (const auto& [item, off] : {std::make_pair(".insert-menu-select", midiEffect),
							 std::make_pair(".insert-menu-remove", !loaded)})
						if (Rml::Element* found = m_insertMenu->QuerySelector(item))
						{
							if (off)
								found->SetAttribute("disabled", "");
							else
								found->RemoveAttribute("disabled");
						}
				}
			}
			break;
		case Rml::EventId::Click:
			if (m_sendMenu && target->Closest("menu") == m_sendMenu.get() && !target->HasAttribute("disabled"))
			{
				const Json* channel = findIn(m_project, "channels", m_sendChannel);
				if (channel != nullptr && m_sendNumber >= 1 && m_sendNumber <= 8)
				{
					if (target->IsClassSet("send-pre"))
						setSend(m_sendChannel, m_sendNumber, "preFader", m_sendPre);
					else if (target->IsClassSet("send-add-effect") && m_addEffectTrack)
						m_addEffectTrack(*target, m_sendTracks, m_sendNumber);
				}
			}
			// S: Ctrl-click (Cmd on macOS) solos exclusively, Alt-click and click and hold switch solo defeat
			// (reference manual p. 466); L listens.
			if (const auto control = target->GetAttribute<Rml::String>("control", "");
				(control == "solo" || control == "listen") && m_channel.is_object())
			{
				const auto held = [&event](const char* key) { return event.GetParameter<int>(key, 0) != 0; };
				Json parameters = control == "solo" ? soloClick(m_channel, held("ctrl_key") || held("meta_key"),
														  held("alt_key") || m_soloHold.held(*target))
													: Json{{"listen", !m_channel.value("listen", false)}};
				parameters["channel"] = m_channel.at("id");
				m_binding.send("channel.set", std::move(parameters), whenRefused());
			}
			if (target->IsClassSet("inspector-edit") && m_editChannel && m_track != 0)
				m_editChannel(m_track); // Edit Channel Settings (reference manual p. 500)
			if (target->IsClassSet("inspector-articulation-setup") && m_setupArticulations && m_track != 0)
				m_setupArticulations(m_track);
			// The Arranger Track section: Open Arranger Editor, a step's arrow plays from it, an event's triggers it.
			if (target->IsClassSet("inspector-arranger-editor") && m_openArranger)
				m_openArranger();
			if (const Rml::Element* row = target->GetParentNode();
				row != nullptr && !target->HasAttribute("disabled") && target->IsClassSet("arranger-locate"))
				m_binding.send("arranger.goToStep", {{"step", row->GetAttribute<int>("step", 0)}}, whenRefused());
			if (const Rml::Element* row = target->GetParentNode();
				row != nullptr && !target->HasAttribute("disabled") && target->IsClassSet("arranger-trigger"))
				m_binding.send("arranger.trigger",
					{{"event", std::strtoull(row->GetAttribute<Rml::String>("event", "0").c_str(), nullptr, 10)}},
					whenRefused());
			// A click on a step selects it, with Shift from the step clicked last, with Ctrl (Cmd) adds or removes it
			// (p. 410); not on its arrow and its repeat mode.
			if (const Rml::Element* row = stepRow(*target); row != nullptr && !target->IsClassSet("arranger-locate") &&
				target->GetTagName() != "select" && target->Closest("select") == nullptr)
			{
				const int index = row->GetAttribute<int>("step", -1);
				const auto found = std::find(m_selectedSteps.begin(), m_selectedSteps.end(), index);
				if (event.GetParameter<int>("shift_key", 0) != 0 && m_stepAnchor >= 0)
				{
					m_selectedSteps.clear();
					for (int each = std::min(index, m_stepAnchor); each <= std::max(index, m_stepAnchor); ++each)
						m_selectedSteps.push_back(each);
				}
				else if (event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0)
				{
					if (found == m_selectedSteps.end())
						m_selectedSteps.push_back(index);
					else
						m_selectedSteps.erase(found);
					m_stepAnchor = index;
				}
				else
				{
					m_selectedSteps = {index};
					m_stepAnchor = index;
				}
				m_stale = true;
			}
			// Retrospective Recording opens its pop-up menu, whose items insert or empty the track's buffer (pp.
			// 354-356).
			if (Rml::Element* button = target->IsClassSet("inspector-retrospective")
					? target
					: target->Closest(".inspector-retrospective");
				button != nullptr && m_retrospectiveMenu)
			{
				// Insert as Cycle Recording only for input from two or more cycle laps (p. 355, #2067), as the answer
				// to this opening says, not to an earlier one (#2096).
				if (Rml::Element* item = m_retrospectiveMenu->QuerySelector(".retrospective-cycle"); item != nullptr)
				{
					item->SetAttribute("disabled", "");
					if (m_track != 0)
						m_binding.send("midi.getRetrospective", {{"track", m_track}},
							[this, item = item->GetObserverPtr(), opened = ++m_retrospectiveOpened](
								const engine::Result& result)
							{
								if (!item || opened != m_retrospectiveOpened)
									return;
								if (result.ok() && result.value.at("cycleLaps").get<size_t>() > 1)
									item->RemoveAttribute("disabled");
								else
									item->SetAttribute("disabled", "");
							});
				}
				openMenu(*m_retrospectiveMenu.get(),
					{button->GetAbsoluteLeft(), button->GetAbsoluteTop() + button->GetOffsetHeight()});
			}
			if (m_track != 0 && !target->HasAttribute("disabled") &&
				(target->IsClassSet("retrospective-linear") || target->IsClassSet("retrospective-cycle")))
				m_binding.send("midi.insertRetrospective",
					{{"track", m_track}, {"cycle", target->IsClassSet("retrospective-cycle")}}, whenRefused());
			if (m_track != 0 && target->IsClassSet("retrospective-empty"))
				m_binding.send("midi.clearRetrospective", {{"track", m_track}}, whenRefused());
			// Remove Touched removes the step right-clicked, Remove Selected the steps selected (p. 410).
			if (target->IsClassSet("arranger-remove-selected") && !target->HasAttribute("disabled") &&
				!m_selectedSteps.empty())
				m_binding.send("arranger.setChain",
					{{"chain", m_arrangerChain.value("chain", Json())}, {"removeSteps", m_selectedSteps}},
					whenRefused());
			if (target->IsClassSet("arranger-remove-touched") && !target->HasAttribute("disabled") &&
				m_touchedStep >= 0)
				m_binding.send("arranger.setChain",
					{{"chain", m_arrangerChain.value("chain", Json())}, {"removeSteps", {m_touchedStep}}},
					whenRefused());
			// The Track Versions section's buttons, and the version list, in which a click activates a version.
			if (target->IsClassSet("inspector-version-add"))
				versionCommand("trackVersion.add");
			if (target->IsClassSet("inspector-version-duplicate"))
				versionCommand("trackVersion.duplicate");
			if (target->IsClassSet("inspector-version-remove") && !target->IsClassSet("unavailable"))
				versionCommand("trackVersion.remove");
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->IsClassSet("inspector-version") && up->HasAttribute("version"))
				{
					if (const std::vector<uint64_t> tracks = versioned(); !tracks.empty())
						m_binding.send("trackVersion.activate",
							{{"tracks", tracks}, {"version", up->GetAttribute<int>("version", 1)}}, whenRefused());
					break;
				}
			// Show Additional Functions (p. 1302, #2120) opens its pop-up menu: Show only used Expressions shows only
			// the rows of the expressions the track's notes have points of, the others set the visibility.
			if (target->IsClassSet("inspector-expression-functions") && m_expressionMenu)
				openMenu(*m_expressionMenu.get(),
					{target->GetAbsoluteLeft(), target->GetAbsoluteTop() + target->GetOffsetHeight()});
			// Load and Save Input Assignment (pp. 1302, 1304) ask for the file.
			if (m_track != 0 && m_inputAssignmentFile &&
				(target->IsClassSet("expression-load-inputs") || target->IsClassSet("expression-save-inputs")))
				m_inputAssignmentFile(m_track, target->IsClassSet("expression-save-inputs"));
			if (target->IsClassSet("expression-used") && m_channel.is_object())
			{
				m_onlyUsed = !m_onlyUsed;
				showNoteExpression(m_channel.at("noteExpression"));
			}
			if (m_track != 0 &&
				(target->IsClassSet("expression-all-visible") || target->IsClassSet("expression-only-edited")))
			{
				Json hidden = Json::array();
				for (size_t i = 0; i < engine::g_pointExpressionNames.size(); ++i)
					if (target->IsClassSet("expression-only-edited") && i != m_expression)
						hidden.push_back(engine::g_pointExpressionNames.at(i));
				m_binding.send("noteExpression.set", {{"track", m_track}, {"hidden", hidden}}, whenRefused());
			}
			// A click on an expression's row selects it for Parameter Details.
			if (const Rml::Element* row = target->HasAttribute("expression") ? target : target->Closest("[expression]");
				row != nullptr && m_channel.is_object())
			{
				m_expression =
					std::min(row->GetAttribute<size_t>("expression", 0), engine::g_pointExpressionNames.size() - 1);
				learn(false);
				showNoteExpression(m_channel.at("noteExpression"));
			}
			// Add "x" to Quick Controls Slot (p. 1009), from an insert slot's context menu: the slot of its submenu.
			if (target->HasAttribute("qc-insert-slot") && !target->HasAttribute("disabled"))
				assignMenuParameter(target->GetAttribute<int>("qc-insert-slot", -1));
			// Show Automated QC Assignments (pp. 1012-1013) and Remove All QC Assignments (p. 1010), from the Quick
			// Controls section header's context menu.
			if (target->IsClassSet("quickcontrols-show-automated") && m_track != 0)
				showAutomatedQuickControls();
			if (target->IsClassSet("quickcontrols-remove-all") && m_track != 0)
				m_binding.send("quickControl.clear", {{"track", m_track}}, whenRefused());
			// Get Default QCs from Plug-in (p. 1010).
			if (target->IsClassSet("quickcontrols-defaults") && !target->HasAttribute("disabled") && m_track != 0)
				m_binding.send("quickControl.loadDefaults", {{"track", m_track}}, whenRefused());
			// The selector of all automatable parameters (p. 1012): the target, empty for No Parameter.
			if (target->HasAttribute("qc-target") && m_track != 0)
			{
				const auto chosen = target->GetAttribute<Rml::String>("qc-target", "");
				m_binding.send("quickControl.assign",
					{{"track", m_track}, {"slot", m_quickTargetSlot},
						{"target", chosen.empty() ? Json() : Json::parse(chosen, nullptr, false)}},
					whenRefused());
			}
			// The Presets submenu's items (pp. 1011, 244).
			if (target->HasAttribute("qc-preset") && m_track != 0)
				m_binding.send("quickControl.loadPreset",
					{{"track", m_track}, {"name", target->GetAttribute<Rml::String>("qc-preset", "")}}, whenRefused());
			if (target->IsClassSet("quickcontrols-save-preset") && m_track != 0)
				openQuickPresetDialog("");
			if (target->HasAttribute("qc-rename-preset"))
				openQuickPresetDialog(target->GetAttribute<Rml::String>("qc-rename-preset", ""));
			if (target->HasAttribute("qc-remove-preset"))
				m_binding.send("quickControl.removePreset",
					{{"name", target->GetAttribute<Rml::String>("qc-remove-preset", "")}}, whenRefused());
			// A MIDI effect's edit button opens and closes its control panel.
			if (target->IsClassSet("midi-effect-edit") && target->GetParentNode() != nullptr &&
				target->GetParentNode()->GetParentNode() != nullptr)
			{
				Rml::Element& slot = *target->GetParentNode()->GetParentNode();
				slot.SetClass("open", !slot.IsClassSet("open"));
			}
			// An insert slot's name: an empty slot opens the effect selector, a loaded one its control panel (pp.
			// 544, 563); the edit button does the same as the name.
			if (auto* box = (target->IsClassSet("insert-name") || target->IsClassSet("insert-edit"))
					? target->Closest(".insert")
					: nullptr;
				box != nullptr && m_channel.is_object())
			{
				const int slotIndex = box->GetAttribute<int>("slot", -1);
				const Json& slotIds = m_channel.value("slots", Json::array());
				const Json* slot = slotIndex >= 0 && static_cast<size_t>(slotIndex) < slotIds.size()
					? findIn(m_project, "slots", slotIds.at(slotIndex))
					: nullptr;
				if (slot == nullptr)
				{
					if (target->IsClassSet("insert-name") && m_effectMenu.get() != nullptr)
						openEffectMenu(*target);
				}
				else
				{
					const uint64_t id = slot->at("id").get<uint64_t>();
					if (m_openPanels.count(id) != 0)
						m_openPanels.erase(id);
					else
						m_openPanels.insert(id);
					setClass(*box, "open", m_openPanels.count(id) != 0);
				}
			}
			// The effect selector's and a slot's context menu's items.
			if (m_effectMenu.get() != nullptr && target->Closest("menu") == m_effectMenu.get())
				effectMenuClick(event);
			if (m_insertMenu.get() != nullptr && target->Closest("menu") == m_insertMenu.get())
				insertMenuClick(*target);
			// A section's header opens and closes it; an Alt-click on the Basics header opens the Choose Track Color
			// pane instead (ui::ColorMenu, reference manual p. 113).
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->IsClassSet("section-header"))
				{
					// The closest section, as a header can sit in a title row (the Arranger Track section's).
					if (Rml::Element* section = up->Closest(".inspector-section"); section != nullptr &&
						(event.GetParameter<int>("alt_key", 0) == 0 ||
							section->GetAttribute<Rml::String>("section", "") != "basics"))
						section->SetClass("collapsed", !section->IsClassSet("collapsed"));
					break;
				}
			break;
		case Rml::EventId::Dblclick:
			// A time signature event's pattern opens the Click Pattern Editor on its own pattern (pp. 183, 321).
			if (const Rml::Element* pattern = target->IsClassSet("signature-event-pattern")
					? target
					: target->Closest(".signature-event-pattern"))
				if (const Rml::Element* row =
						pattern->IsClassSet("signature-event-row") ? pattern : pattern->Closest(".signature-event-row"))
					openSignaturePattern(row->GetAttribute<int64_t>("signature-bar", 0));
			// A step's name opens with Alt and a double click (reference manual p. 405), not with a plain one.
			for (Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->GetAttribute<Rml::String>("control", "") == "arrangerEventName")
				{
					if (event.GetParameter<int>("alt_key", 0) != 0)
						up->RemoveAttribute("disabled");
					else
						up->SetAttribute("disabled", "");
					break;
				}
			break;
		case Rml::EventId::Mouseup:
			if (Rml::ElementDocument* document = m_root->GetOwnerDocument())
				document->RemoveEventListener(Rml::EventId::Mouseup, this);
			dropOnChain(event);
			break;
		case Rml::EventId::Change:
			if (!m_showing && !m_dropping && target->HasAttribute("control"))
			{
				change(*target, event);
			}
			else if (!m_showing && target->IsClassSet("insert-search") && m_effectMenu.get() != nullptr &&
				target->Closest("menu") == m_effectMenu.get())
			{
				// The search narrows the selector to the effects whose name has the text, in any case. Matched
				// against the names, not the items' RML, where & < > are entities.
				const std::string search = text::asciiLower(target->GetAttribute<Rml::String>("value", ""));
				for (int i = 0; i < m_effectMenu->GetNumChildren(); ++i)
					if (Rml::Element* item = m_effectMenu->GetChild(i); item->HasAttribute("effect"))
					{
						const Json* effect = builtinEffect(m_processors, item->GetAttribute<Rml::String>("effect", ""));
						const std::string name =
							effect != nullptr ? text::asciiLower(effect->at("name").get<std::string>()) : "";
						setClass(*item, "hidden", name.find(search) == std::string::npos);
					}
			}
			break;
		case Rml::EventId::Blur:
			if (target->IsClassSet("notepad") && !m_dropping)
				saveNotes();
			break;
		case Rml::EventId::Dragstart:
		case Rml::EventId::Drag:
		case Rml::EventId::Dragend:
			dragDivider(*target, event);
			break;
		case Rml::EventId::Keydown:
			if (target->IsClassSet("notepad") &&
				event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
			{
				target->Blur();
				event.StopPropagation();
			}
			showStepPointer(event); // a modifier key may change what a press there does
			break;
		case Rml::EventId::Keyup:
			showStepPointer(event);
			break;
		default:
			break;
		}
	}

	void Inspector::dropOnChain(Rml::Event& event)
	{
		const std::optional<int> step = std::exchange(m_stepPressed, std::nullopt);
		const std::optional<uint64_t> added = std::exchange(m_eventPressed, std::nullopt);
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr ||
			(!target->IsClassSet("inspector-arranger-steps") &&
				target->Closest(".inspector-arranger-steps") == nullptr))
			return;
		// On a step's upper half before it, on its lower half after it; beside the steps after the last one.
		const int size = static_cast<int>(m_arrangerChain.value("steps", Json::array()).size());
		int to = size;
		if (Rml::Element* row = stepRow(*target))
		{
			to = row->GetAttribute<int>("step", 0);
			if (step == to) // a click
				return;
			if (event.GetParameter<float>("mouse_y", 0.0F) >= row->GetAbsoluteTop() + (row->GetOffsetHeight() / 2))
				++to;
		}
		Json parameters = {{"chain", m_arrangerChain.value("chain", Json())}, {"to", to}};
		if (step)
		{
			// The steps selected move together if the one dragged is one of them.
			const bool selected =
				std::find(m_selectedSteps.begin(), m_selectedSteps.end(), *step) != m_selectedSteps.end();
			parameters["moveSteps"] = selected ? m_selectedSteps : std::vector<int>{*step};
			parameters["copy"] = event.GetParameter<int>("alt_key", 0) != 0;
		}
		else if (added)
		{
			parameters["addEvents"] = {*added};
		}
		else if (event.GetType() == g_arrangerDrop) // from the lane, which leaves them where they are
		{
			Rml::StringList ids;
			Rml::StringUtilities::ExpandString(ids, event.GetParameter<Rml::String>("events", ""), ' ');
			Json events = Json::array();
			for (const Rml::String& id : ids)
				events.push_back(std::strtoull(id.c_str(), nullptr, 10));
			parameters["addEvents"] = std::move(events);
			event.StopPropagation();
		}
		else
		{
			return;
		}
		m_binding.send("arranger.setChain", std::move(parameters), whenRefused());
	}

	void Inspector::showStepPointer(const Rml::Event& event)
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::Element* under = event.GetTargetElement();
		if (event.GetId() == Rml::EventId::Keydown || event.GetId() == Rml::EventId::Keyup)
			if (Rml::Context* context =
					root->GetContext()) // the key's target is the focus; the pointer is under the mouse
				under = context->GetHoverElement();
		// As at the press (Mousedown): a step's row, not its buttons, where a press runs a command.
		const bool drags = under != nullptr && under->GetTagName() != "button" && under->GetTagName() != "select" &&
			under->Closest("select") == nullptr && stepRow(*under) != nullptr;
		if (Rml::Element* old = m_pointerStep.get(); old != nullptr && old != under)
			old->RemoveAttribute("pointer");
		m_pointerStep = drags ? under->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
		if (drags)
			setPointer(*under, heldModifiers(event).alt ? "copy" : "");
	}

	void Inspector::showDivider(int gap)
	{
		Rml::ElementList gaps;
		m_root->QuerySelectorAll(gaps, ".midi-divider");
		for (Rml::Element* each : gaps)
			setClass(*each, "at", each->GetAttribute<int>("gap", -1) == gap);
	}

	void Inspector::dragDivider(Rml::Element& target, const Rml::Event& event)
	{
		if (event == Rml::EventId::Dragstart)
		{
			const Rml::Element* grip = target.IsClassSet("midi-divider") ? &target : target.GetParentNode();
			if (grip == nullptr || !grip->IsClassSet("midi-divider") || !m_channel.contains("midiInserts"))
				return;
			m_dividerTo = m_channel.at("midiInserts").at("divider").get<int>();
			m_dividerChannel = m_channel.at("id");
			return;
		}
		if (m_dividerTo < 0)
			return;
		// The divider goes to the place nearest to the mouse; the drag's end moves it there (p. 1105).
		const float mouse = event.GetParameter("mouse_y", 0.0F);
		Rml::ElementList gaps;
		m_root->QuerySelectorAll(gaps, ".midi-divider");
		float nearest = std::numeric_limits<float>::max();
		for (Rml::Element* each : gaps)
		{
			const float middle = each->GetAbsoluteOffset(Rml::BoxArea::Border).y +
				(each->GetBox().GetSize(Rml::BoxArea::Border).y / 2.0F);
			if (std::abs(middle - mouse) < nearest)
			{
				nearest = std::abs(middle - mouse);
				m_dividerTo = each->GetAttribute<int>("gap", m_dividerTo);
			}
		}
		showDivider(m_dividerTo);
		if (!(event == Rml::EventId::Dragend))
			return;
		const int to = m_dividerTo;
		m_dividerTo = -1;
		if (m_channel.at("midiInserts").at("divider") != to)
			sendChannel({{"midiInserts", {{"divider", to}}}});
	}

	void Inspector::change(Rml::Element& control, const Rml::Event& event)
	{
		const auto name = control.GetAttribute<Rml::String>("control", "");
		if (name.rfind("send-", 0) == 0)
		{
			changeSend(control, event);
			return;
		}
		if (name == "name")
		{
			m_binding.send("track.set", {{"track", m_track}, {"name", event.GetParameter<Rml::String>("value", "")}});
			return;
		}
		if (name == "versionName")
		{
			// Renaming the active version renames it on every selected track (reference manual p. 236).
			const auto value = event.GetParameter<Rml::String>("value", "");
			if (value.empty())
				m_stale = true; // the engine refuses an empty name: show the version's own again
			else if (const std::vector<uint64_t> tracks = versioned(); !tracks.empty())
				m_binding.send("trackVersion.set", {{"tracks", tracks}, {"name", value}}, whenRefused());
			return;
		}
		if (name == "arrangerJumpMode")
		{
			m_binding.send(
				"arranger.setMode", {{"jumpMode", event.GetParameter<Rml::String>("value", "none")}}, whenRefused());
			return;
		}
		if (name == "arrangerEventName")
		{
			// Renames the step's arranger event; an empty name keeps the old one, which the name still shows.
			control.SetAttribute("disabled", "");
			if (const auto value = event.GetParameter<Rml::String>("value", ""); !value.empty())
				m_binding.send("arranger.set",
					{{"event", std::strtoull(control.GetAttribute<Rml::String>("event", "0").c_str(), nullptr, 10)},
						{"name", value}},
					whenRefused());
			return;
		}
		if (name == "arrangerRepeats" || name == "arrangerMode")
		{
			changeStep(control, name, event.GetParameter<Rml::String>("value", ""));
			return;
		}
		if (name == "signatureEventBar" || name == "signatureEventSignature")
		{
			changeSignatureEvent(control, name, event.GetParameter<Rml::String>("value", ""));
			return;
		}
		if (name == "editInPlace")
		{
			m_binding.send("editor.inPlace",
				{{"tracks", {m_track}}, {"open", event.GetParameter<bool>("value", false)}}, whenRefused());
			return;
		}
		if (name == "timeBase")
		{
			const bool linear = event.GetParameter<bool>("value", false);
			const Json* track = findIn(m_project, "tracks", m_track);
			if (track != nullptr && (track->at("timeBase") == "linear") != linear)
				m_binding.send(
					"track.set", {{"track", m_track}, {"timeBase", linear ? "linear" : "musical"}}, whenRefused());
			return;
		}
		if (name == "freeze")
		{
			// Freeze Channel (reference manual pp. 220, 991-993): the active track only, whatever else is selected
			// (p. 220), through the app's freeze or unfreeze options.
			if (m_freezeChannel && m_track != 0)
				m_freezeChannel(m_track);
			m_stale = true; // shows the track's frozen state again while the dialog opens
			return;
		}
		if (name == "inputTransformer")
		{
			const auto value = event.GetParameter<Rml::String>("value", "off");
			const std::string mode = inputTransformerMode(m_channel);
			if (value == "open")
			{
				m_stale = true; // shows the mode again
				if (m_openInputTransformer)
					m_openInputTransformer(m_track, mode == "project");
			}
			else if (value != mode)
			{
				sendChannel({{"inputTransformer", {{"mode", value}}}});
			}
			return;
		}
		if (name == "articulationMap")
		{
			const uint64_t map = std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
			m_binding.send("track.set", {{"track", m_track}, {"articulationMap", map}}, whenRefused());
			return;
		}
		if (name == "followChords" || name == "followVoice" || name == "followVoicings" || name == "followMaster" ||
			name == "liveInput")
		{
			const auto value = event.GetParameter<Rml::String>("value", "");
			Json parameters = {{"track", m_track}};
			if (name == "followMaster")
				parameters["master"] = std::strtoull(value.c_str(), nullptr, 10);
			else if (name == "liveInput")
				parameters["liveInput"] = value;
			else if (name == "followChords")
				parameters["mode"] = value;
			else
				parameters[name == "followVoice" ? "voice" : "voicings"] = value;
			m_binding.send("chord.follow", parameters, whenRefused());
			return;
		}
		// The chord track's settings (chord.setTrack).
		if (name.rfind("chord", 0) == 0)
		{
			Json parameters;
			if (name == "chordAdaptiveVoicings" || name == "chordAutomaticScales" || name == "chordAcousticFeedback")
			{
				std::string key = name.substr(5);
				key[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[0])));
				parameters[key] = event.GetParameter<bool>("value", false);
			}
			else if (name == "chordAddRoot" || name == "chordDuplicateRoot" || name == "chordFattenUp")
			{
				std::string key = name.substr(5);
				key[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[0])));
				parameters["voicing"] = {{key, event.GetParameter<bool>("value", false)}};
			}
			else if (name == "chordVoicingLibrary")
			{
				parameters["voicing"] = {{"library", event.GetParameter<Rml::String>("value", "basic")}};
			}
			else if (name == "chordVoicingStyle")
			{
				parameters["voicing"] = {{"style", event.GetParameter<Rml::String>("value", "")}};
			}
			else
			{
				const auto number = static_cast<int>(std::lround(event.GetParameter<float>("value", 0.0F)));
				if (name == "chordOctaveOffset")
					parameters["octaveOffset"] = number;
				else if (name == "chordShift")
					parameters["shiftChords"] = static_cast<int64_t>(number) * g_ticksPerShownTick;
				else if (name == "chordLowestRoot")
					parameters["voicing"] = {{"lowestRoot", number}};
				else if (name == "chordLowest")
					parameters["voicing"] = {{"lowest", number}};
				else if (name == "chordHighest")
					parameters["voicing"] = {{"highest", number}};
			}
			if (!parameters.is_null())
				m_binding.send("chord.setTrack", parameters, whenRefused());
			return;
		}
		if (!m_channel.is_object())
			return;
		if (name.rfind("quickControl-", 0) == 0)
		{
			changeQuickControl(name, control, event);
			return;
		}
		if (name == "quickControls-read" || name == "quickControls-write")
		{
			sendQuickAutomation(name == "quickControls-write", event.GetParameter<bool>("value", false));
			m_stale = true; // the button shows the lanes' state again
			return;
		}
		if (name == "quickControls-learn")
		{
			m_quickLearning = event.GetParameter<bool>("value", false);
			m_quickLearnSlot = -1;
			m_quickLearned = Json();
			m_stale = true; // no slot shows selected
			return;
		}
		if (name.rfind("modifiers-", 0) == 0)
		{
			changeModifier(name, event);
			return;
		}
		if (name.rfind("midiInserts-", 0) == 0 || name.rfind("midiSends-", 0) == 0)
		{
			changeMidiEffect(name, event);
			return;
		}
		if (name.rfind("inserts-", 0) == 0)
		{
			changeInsert(name, event);
			return;
		}
		if (name == "noteExpression-bypass")
		{
			m_binding.send("noteExpression.set",
				{{"track", m_track}, {"bypass", event.GetParameter<bool>("value", false)}}, whenRefused());
			return;
		}
		if (name == "noteExpression-visible")
		{
			// The expression of the row shown or hidden in the key editor (p. 1301, #2120).
			const Rml::Element* row = control.Closest("[expression]");
			const size_t index = row != nullptr ? row->GetAttribute<size_t>("expression", 0) : 0;
			const std::string type =
				engine::g_pointExpressionNames.at(std::min(index, engine::g_pointExpressionNames.size() - 1));
			Json hidden = Json::array();
			for (const Json& each : m_channel.at("noteExpression").value("hidden", Json::array()))
				if (each != type)
					hidden.push_back(each);
			if (!event.GetParameter<bool>("value", false))
				hidden.push_back(type);
			m_binding.send("noteExpression.set", {{"track", m_track}, {"hidden", hidden}}, whenRefused());
			return;
		}
		if (name == "noteExpression-color")
		{
			m_binding.send("noteExpression.set",
				{{"track", m_track},
					{"colors",
						{{{"type", engine::g_pointExpressionNames.at(m_expression)},
							{"color", event.GetParameter<Rml::String>("value", "")}}}}},
				whenRefused());
			return;
		}
		if (name == "noteExpression-input")
		{
			sendExpressionInput({{"input", event.GetParameter<Rml::String>("value", "none")}});
			return;
		}
		if (name == "noteExpression-max" || name == "noteExpression-min")
		{
			sendExpressionInput({{name.substr(name.size() - 3), event.GetParameter<float>("value", 0.0F)}});
			return;
		}
		if (name == "noteExpression-learn")
		{
			learn(event.GetParameter<bool>("value", false));
			return;
		}
		if (name == "volume" || name == "pan")
		{
			// A drag, wheel turns or a held arrow key: one undo step.
			const double number = event.GetParameter<float>("value", 0.0F);
			const Json channel = m_channel.at("id");
			const Json step = {{"command", "channel.set"},
				{"parameters", {{"channel", channel}, {name, name == "volume" ? number : number / 100.0}}}};
			sendFieldStep(event.GetParameter<int>("gesture", 0), stepKey(m_stepOwner, channel, name),
				static_cast<float>(number), name == "volume" ? "Change Volume" : "Change Pan", Json::array({step}));
			return;
		}
		std::string key = name;
		Json value;
		if (name == "mute" || name == "monitor" || name == "record")
		{
			key = name == "record" ? "recordEnable" : name;
			value = event.GetParameter<bool>("value", false);
		}
		else if (const auto picked = event.GetParameter<Rml::String>("value", ""); name == "input" &&
			(picked == "all" || picked == "chordPads" || picked == "none" || picked.find("/in/") != std::string::npos))
		{
			key = "midiInput"; // a MIDI or instrument track's
			value = picked;
			if (m_shiftAlt) // that of every selected MIDI or instrument track, in one undo step (p. 348)
			{
				Json commands = Json::array();
				for (const uint64_t id : m_selected)
					if (const Json* track = findIn(m_project, "tracks", id);
						track != nullptr && (track->at("type") == "midi" || track->at("type") == "instrument"))
						commands.push_back({{"command", "channel.set"},
							{"parameters", {{"channel", track->at("channel")}, {key, value}}}});
				sendChannelChoice({{key, value}}, std::move(commands));
				return;
			}
		}
		else if (const Json* track = findIn(m_project, "tracks", m_track);
			name == "output" && track != nullptr && track->at("type") == "midi")
		{
			changeMidiOutput(event.GetParameter<Rml::String>("value", "0"));
			return;
		}
		else if (name == "input" || name == "output")
		{
			value = std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
		}
		else if (name == "device")
		{
			value = event.GetParameter<Rml::String>("value", "");
		}
		else if (name == "midiChannel")
		{
			const auto chosen = event.GetParameter<Rml::String>("value", "any");
			const Json midiChannel = chosen == "any" ? Json(nullptr) : Json(std::stoi(chosen));
			if (m_channel.value("midiChannel", Json()) != midiChannel)
				sendChannelChoice({{"midiChannel", midiChannel}});
			return;
		}
		else if (name == "bank")
		{
			// Banks 1 to 16384 as typed; anything else, such as "Off", is none.
			const auto typed = event.GetParameter<Rml::String>("value", "");
			char* end = nullptr;
			const long number = std::strtol(typed.c_str(), &end, 10);
			const bool valid = end != typed.c_str() && *end == '\0' && number >= 1 && number <= 16384;
			const Json bank = valid ? Json(number - 1) : Json(nullptr);
			m_stale = true; // shows the bank as it is, such as "Off" for text that isn't one
			if (m_channel.value("bank", Json()) != bank)
				sendChannelChoice({{"bank", bank}});
			return;
		}
		else if (name == "program")
		{
			if (Json patch = midipatches::choose(m_channel, event.GetParameter<Rml::String>("value", "off"));
				!patch.is_null())
				sendChannelChoice(std::move(patch));
			return;
		}
		// Not what it is already, such as a drop-down list that show filled.
		if (value.is_null() || m_channel.value(key, Json()) == value)
			return;
		sendChannelChoice({{key, std::move(value)}});
	}

	void Inspector::changeModifier(const std::string& control, const Rml::Event& event)
	{
		const Json current = m_channel.value("modifiers", Json());
		if (!current.is_object())
			return;
		const std::vector<std::string> path = modifierPath(control);
		const std::string& key = path[0];
		if (key == "bypass")
		{
			const bool bypass = event.GetParameter<bool>("value", false);
			if (current.at("bypass") != bypass)
				sendChannel({{"modifiers", {{"bypass", bypass}}}});
			return;
		}
		const size_t index = path.size() > 1 && path[1] == "1" ? 1 : 0;
		// A generator or range changes only the field given: channel.set keeps the rest.
		Json pair = Json::array({Json::object(), Json::object()});
		if (path.size() == 3 && path[2] == "target")
		{
			const auto target = event.GetParameter<Rml::String>("value", "");
			const Json& before = current.at(key).at(index);
			if (before.at("target") == target)
				return;
			pair[index]["target"] = target;
			// A generator going from pitches or velocities to ticks or back keeps the numbers it shows, as far as
			// they fit, rather than values in the other unit: Pitch -12 to 12 would show as Position 0 to 0 (#870).
			// Its values go with every new target, from the channel shown: keys stepping through the open list send a
			// target for each step, before the channel has the steps before, and the last one sent decides.
			if (key == "random")
			{
				const bool from = showsTicks(before);
				const bool to = showsTicks(Json{{"target", target}});
				const int64_t limit = to ? engine::midi::g_maxRandomTicks / g_ticksPerShownTick : 127;
				for (const char* field : {"minimum", "maximum"})
				{
					const auto value = before.at(field).get<int64_t>();
					if (from == to)
					{
						pair[index][field] = value;
						continue;
					}
					const int64_t shown = std::clamp<int64_t>(
						to ? value : std::llround(static_cast<double>(value) / g_ticksPerShownTick), -limit, limit);
					pair[index][field] = to ? shown * g_ticksPerShownTick : shown;
				}
			}
			sendChannel({{"modifiers", {{key, std::move(pair)}}}});
			return;
		}
		int64_t value = std::llround(event.GetParameter<float>("value", 0.0F));
		Json modifiers = Json::object();
		if (path.size() == 1)
		{
			modifiers[key] = value;
		}
		else if (path.size() == 2)
		{
			Json fraction = current.at(key); // numerator and denominator both
			fraction[index] = value;
			modifiers[key] = std::move(fraction);
		}
		else
		{
			if (key == "random" && showsTicks(current.at(key).at(index)))
				value *= g_ticksPerShownTick;
			pair[index][path[2]] = value;
			modifiers[key] = std::move(pair);
		}
		// What it is already, such as a value typed again: no undo step. Not during a gesture, whose earlier steps the
		// channel shown may not have yet: a drag back to where it started must still send that value.
		const int gesture = event.GetParameter<int>("gesture", 0);
		Json changed = current;
		if (path.size() == 1)
			changed[key] = value;
		else if (path.size() == 2)
			changed[key][index] = value;
		else
			changed[key][index][path[2]] = value;
		if (gesture == 0 && changed == current)
			return;
		// A drag, wheel turns or a held arrow key: one undo step.
		const Json channel = m_channel.at("id");
		const Json step = {
			{"command", "channel.set"}, {"parameters", {{"channel", channel}, {"modifiers", std::move(modifiers)}}}};
		sendFieldStep(gesture, stepKey(m_stepOwner, channel, control), event.GetParameter<float>("value", 0.0F),
			"Change MIDI Modifiers", Json::array({step}));
	}

	void Inspector::sendFieldStep(
		int gesture, const std::string& key, float shown, std::string description, Json commands)
	{
		sendControlStep(gesture, key, widgets::format(shown), std::move(description), std::move(commands));
	}

	void Inspector::sendControlStep(
		int gesture, const std::string& key, const Json& shown, std::string description, Json commands)
	{
		// Once the last step is answered, the field shows the engine's value: no project read follows a step that
		// changed only the channel, whose channel.changed the event display's project took meanwhile (#1881).
		m_binding.sendStep(
			gesture, key, std::move(description), std::move(commands),
			// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::string; out of memory only
			[this, alive = std::weak_ptr<bool>(m_alive), key](const engine::Result&)
			{
				if (!alive.expired() && !m_binding.sending(key))
					m_stale = true;
			},
			shown);
	}

	std::string Inspector::fieldValue(const std::string& key, std::string value) const
	{
		const Json* shown = m_binding.shown(key, m_read);
		if (shown != nullptr)
			return shown->get<std::string>();
		return value;
	}

	void Inspector::sendChannelChoice(Json parameters, Json commands)
	{
		// Bank and program share a record: a device patch may set both, while a bank typed changes only the bank.
		std::string name = parameters.begin().key();
		if (parameters.contains("bank") || parameters.contains("program"))
			name = "patch";
		if (parameters.contains("midiPort") || parameters.contains("device"))
			name = "midiOutput";
		if (commands.empty())
		{
			parameters["channel"] = m_channel.at("id");
			commands.push_back({{"command", "channel.set"}, {"parameters", std::move(parameters)}});
		}
		const std::string key = name == "midiInput" || name == "midiOutput"
			? m_stepOwner + "choice " + name
			: stepKey(m_stepOwner, m_channel.at("id"), "choice " + name);
		// Keep earlier choices only while their record is ahead of the displayed channel. A later choice must
		// not revive values from before a change by another client, even without a whole-project read (#1881).
		const Json* previous = m_binding.shown(key, m_read);
		Json shown = previous != nullptr ? previous->at(0) : Json::object();
		for (const Json& command : commands)
		{
			const Json& change = command.at("parameters");
			const std::string id = change.at("channel").dump();
			for (const auto& [field, value] : change.items())
				if (field != "channel")
				{
					shown[id][field] = value;
					// Further choices before the next update compare with the last one sent, so a quick return to
					// the original value still sends it, and patch choices use the latest bank and program.
					if (change.at("channel") == m_channel.at("id"))
						m_channel[field] = value;
				}
		}
		sendControlStep(0, key, Json::array({shown}), name == "midiInput" ? "Change MIDI Input" : "Change channel",
			std::move(commands));
		m_stale = true;
	}

	void Inspector::sendChannel(Json parameters)
	{
		parameters["channel"] = m_channel.at("id");
		m_binding.send("channel.set", std::move(parameters), whenRefused());
	}

	std::function<void(const engine::Result&)> Inspector::whenRefused()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (!alive.expired() && !result.ok())
				m_stale = true;
		};
	}

	void Inspector::saveNotes()
	{
		auto* notes = m_root
			? rmlui_dynamic_cast<Rml::ElementFormControlTextArea*>(m_root->QuerySelector("textarea.notepad"))
			: nullptr;
		if (notes == nullptr || !m_channel.is_object() || notes->GetValue() == m_channel.value("notes", std::string()))
			return;
		sendChannel({{"notes", notes->GetValue()}});
	}
}
