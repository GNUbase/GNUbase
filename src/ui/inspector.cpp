// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/inspector.h"

#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/midi/chords.h"
#include "engine/midi/harmony.h"
#include "engine/midi/modifiers.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "platform/text.h"
#include "ui/channelstrip.h"
#include "ui/chordassistant.h"
#include "ui/cursors.h"
#include "ui/insertrack.h"
#include "ui/localization.h"
#include "ui/midipatches.h"
#include "ui/pannerview.h"
#include "ui/signaturetrack.h"
#include "ui/stringtable.h"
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

		constexpr int g_sends = 16; // engine::g_maxSends

		// An arranger step's repeat modes (reference manual p. 407), as arranger.setChain takes them, with the
		// arranger editor's own names for them.
		constexpr std::array<std::pair<const char*, const char*>, 3> g_arrangerModes = {{
			{"normal", "arrangerEditor.modeNormal"},
			{"repeatForever", "arrangerEditor.modeRepeatForever"},
			{"pauseAfterRepeats", "arrangerEditor.modePauseAfterRepeats"},
		}};

		// The track's name above the sections, which the docking system shows, hides and orders (sections="inspector").
		const char* const g_rml =
			R"(<div class="inspector-header"><span class="inspector-color"/>)"
			R"(<textdisplay class="display inspector-name" control="name" data-i18n-user="")"
			R"( data-i18n-title="inspector.trackName"/><button class="inspector-edit" )"
			R"(data-i18n-title="mixer.editChannelTip" data-i18n="mixer.editChannelShort"/></div>)"
			R"(<div class="inspector-empty" data-i18n="inspector.noTrackSelected"/>)"
			R"(<div class="inspector-sections" sections="inspector">)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.basics" section="basics" data-i18n-label="inspector.section.basics">)"
			R"(<button class="section-header" data-i18n="inspector.section.basics"/><div class="section-body">)"
			R"(<div class="inspector-buttons">)"
			R"(<button type="toggle" class="toggle mute" control="mute" data-i18n-help="help.trackControl.mute" data-i18n-title="trackControls.control.mute" data-i18n="trackControls.muteShort"/>)"
			R"(<button class="toggle solo" control="solo" data-i18n-help="help.trackControl.solo" data-i18n-title="trackControls.control.solo" data-i18n="trackControls.soloShort"/>)"
			// Read and Write Automation (pp. 170-181), which take their clicks themselves as S and L do.
			R"(<button class="toggle read" control="read" data-i18n-help="help.trackControl.read" data-i18n-title="trackControls.control.read">)"
			R"(<svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
			R"(<button class="toggle write" control="write" data-i18n-help="help.trackControl.write" data-i18n-title="trackControls.control.write">)"
			R"(<svg class="icon" src="../icons/track-write-automation.svg"/></button>)"
			R"(<button class="toggle listen" control="listen" data-i18n-title="mixer.listen" )"
			R"(data-i18n="inspector.listenShort"/>)"
			R"(<button type="toggle" class="toggle record" control="record" data-i18n-help="help.trackControl.record" data-i18n-title="trackControls.control.record">)"
			R"(<svg class="icon" src="../icons/track-record-arm.svg"/></button>)"
			R"(<button type="toggle" class="toggle monitor" control="monitor" data-i18n-help="help.trackControl.monitor" data-i18n-title="trackControls.control.monitor">)"
			R"(<svg class="icon" src="../icons/track-monitor.svg"/></button>)"
			// Freeze Channel (reference manual pp. 220, 991-993): lit while the track is frozen, and only audio and
			// instrument tracks have it.
			R"(<button type="toggle" class="toggle freeze" control="freeze" data-i18n-title="mixer.freeze" data-i18n="mixer.freezeShort"/>)"
			R"(<button type="toggle" class="toggle timeBase" control="timeBase" data-i18n-help="help.trackControl.timeBase" data-i18n-title="trackControls.control.timeBase" data-i18n="trackControls.timeBaseShort"/>)"
			// Lock (reference manual pp. 171-180): protects the track's events from editing.
			R"(<button type="toggle" class="toggle lock" control="lock" data-i18n-help="help.trackControl.lock" data-i18n-title="trackControls.control.lock">)"
			R"(<svg class="icon" src="../icons/general-lock.svg"/></button>)"
			R"(<button type="toggle" class="toggle editInPlace" control="editInPlace" data-i18n-help="help.trackControl.editInPlace" data-i18n-title="trackControls.control.editInPlace">)"
			R"(<svg class="icon" src="../icons/tool-draw.svg"/></button>)"
			R"(<button type="toggle" class="toggle latencyCompensation" control="latencyCompensation" data-i18n-help="help.trackControl.latencyCompensation" )"
			R"(data-i18n-title="trackControls.control.latencyCompensation" data-i18n="trackControls.latencyCompensationShort"/>)"
			R"(<button class="toggle inspector-retrospective" data-i18n-title="inspector.retrospective">)"
			R"(<svg class="icon" src="../icons/general-undo.svg"/></button>)"
			R"(</div>)"
			R"(<div class="inspector-row" row="volume"><span class="inspector-label" data-i18n="trackControls.control.volume"/>)"
			R"(<valuefield control="volume" data-i18n-user="" data-i18n-help="help.trackControl.volume" scale="volume")"
			R"( min="-144" max="6" default="0" step="0.5" decimals="1" unit="dB"/></div>)"
			R"(<div class="inspector-row" row="pan"><span class="inspector-label" data-i18n="trackControls.control.pan"/>)"
			R"(<valuefield control="pan" data-i18n-help="help.trackControl.pan" min="-100" max="100" default="0" step="1" decimals="0"/></div>)"
			// A MIDI track's own (p. 176): what it sends as MIDI volume and pan.
			R"(<div class="inspector-row" row="midiVolume"><span class="inspector-label" data-i18n="trackControls.control.volume"/>)"
			R"(<valuefield control="midiVolume" min="0" max="127" default="127" step="1" decimals="0")"
			R"( data-i18n-title="inspector.midiVolume"/></div>)"
			R"(<div class="inspector-row" row="midiPan"><span class="inspector-label" data-i18n="trackControls.control.pan"/>)"
			R"(<valuefield control="midiPan" min="0" max="127" default="64" step="1" decimals="0")"
			R"( data-i18n-title="trackControls.control.midiPan"/></div>)"
			R"(<div class="inspector-row" row="delay"><span class="inspector-label" data-i18n="inspector.delay"/>)"
			R"(<valuefield control="delay" data-i18n-user="" min="-2000" max="2000" default="0" step="1" decimals="2")"
			R"( unit="ms"/>)"
			R"(</div>)"
			// An audio track's extension (pp. 706-707, #185).
			R"(<div class="inspector-row" row="extension" data-i18n-help="help.trackControl.extension")"
			R"( help-link="extensions.md"><span class="inspector-label" data-i18n="panel.extension"/>)"
			R"(<select control="extension" data-i18n-title="inspector.selectExtension"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.routing" section="routing" data-i18n-label="inspector.section.routing">)"
			R"(<button class="section-header" data-i18n="inspector.section.routing"/><div class="section-body">)"
			R"(<div class="inspector-row" row="input"><span class="inspector-label" data-i18n="inspector.input"/>)"
			R"(<select control="input" data-i18n-title="mixer.inputRouting"/></div>)"
			R"(<div class="inspector-row" row="output"><span class="inspector-label" data-i18n="inspector.output"/>)"
			R"(<select control="output" data-i18n-help="help.trackControl.output" data-i18n-title="mixer.outputRouting"/></div>)"
			// An instrument track's instrument, with Edit Instrument, which opens its panel.
			R"(<div class="inspector-row" row="instrument"><span class="inspector-label" data-i18n="trackControls.control.instrument"/>)"
			R"(<select control="instrument" data-i18n-help="help.trackControl.instrument" data-i18n-title="trackControls.control.instrument"/>)"
			R"(<button class="inspector-edit-instrument" data-i18n-title="trackControls.control.editInstrument" data-i18n="mixer.editChannelShort"/></div>)"
			R"(<div class="inspector-row" row="midiChannel"><span class="inspector-label" data-i18n="inspector.channel"/>)"
			R"(<select control="midiChannel" data-i18n-help="help.trackControl.midiChannel" data-i18n-title="trackControls.control.midiChannel"/></div>)"
			R"(<div class="inspector-row" row="device"><span class="inspector-label" data-i18n="devicePanel.device"/>)"
			R"(<select control="device" data-i18n-title="audioConnections.midiDevice"/></div>)"
			R"(<div class="inspector-row" row="bank"><span class="inspector-label" data-i18n="midiDevices.bankLabel"/>)"
			R"(<textdisplay class="display" control="bank" data-i18n-title="inspector.bankSelector"/></div>)"
			R"(<div class="inspector-row" row="program"><span class="inspector-label" data-i18n="midiDevices.programField"/>)"
			R"(<select control="program" data-i18n-help="help.trackControl.program" data-i18n-title="inspector.programSelector"/></div>)"
			R"(<div class="inspector-row" row="inputTransformer"><span class="inspector-label" data-i18n="inspector.transformer"/>)"
			R"(<select control="inputTransformer" data-i18n-title="inspector.inputTransformer"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.devicePanel" section="devicePanel" data-i18n-label="inspector.section.devicePanel">)"
			R"(<button class="section-header" data-i18n="inspector.section.devicePanel"/><div class="section-body"/></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.pre" section="pre" data-i18n-label="inspector.section.pre" default="hidden"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.eq" section="eq" data-i18n-label="inspector.section.eq" default="hidden"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.strip" section="strip" data-i18n-label="inspector.section.strip" default="hidden"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.surround" section="surround" data-i18n-label="inspector.section.surround" default="hidden"/>)"
			R"(<div class="inspector-section collapsed" data-i18n-help="help.inspector.sends" section="sends" data-i18n-label="inspector.section.sends"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.modifiers" section="modifiers" data-i18n-label="inspector.section.modifiers"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.midiInserts" section="midiInserts" data-i18n-label="inspector.section.midiInserts"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.midiSends" section="midiSends" data-i18n-label="inspector.section.midiSends"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.noteExpression" section="noteExpression" data-i18n-label="inspector.section.noteExpression"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.quickControls" section="quickControls" data-i18n-label="inspector.section.quickControls")"
			R"( contextmenu="inspector-quickcontrols-menu"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.chords" section="chords" data-i18n-label="inspector.section.chords">)"
			R"(<button class="section-header" data-i18n="inspector.section.chords"/><div class="section-body">)"
			R"(<div class="inspector-row" row="followChords"><span class="inspector-label" data-i18n="inspector.follow"/>)"
			R"(<select control="followChords" data-i18n-title="inspector.followChordTrack"/></div>)"
			R"(<div class="inspector-row" row="followVoice"><span class="inspector-label" data-i18n="inspector.voice"/>)"
			R"(<select control="followVoice" data-i18n-title="inspector.singleVoice"/></div>)"
			R"(<div class="inspector-row" row="followVoicings"><span class="inspector-label" data-i18n="chordTrack.voicings"/>)"
			R"(<select control="followVoicings" data-i18n-title="inspector.thisTrackVoicings"/></div>)"
			R"(<div class="inspector-row" row="followStartVoicing"><span class="inspector-label" data-i18n="inspector.start"/>)"
			R"(<valuefield control="followStartVoicing" min="-12" max="12" default="0" step="1" decimals="0")"
			R"( data-i18n-title="inspector.startVoicing"/></div>)"
			R"(<div class="inspector-row" row="followMaster"><span class="inspector-label" data-i18n="inspector.master"/>)"
			R"(<select control="followMaster" data-i18n-title="inspector.voicingMasterTrack"/></div>)"
			R"(<div class="inspector-row" row="liveInput"><span class="inspector-label" data-i18n="inspector.liveInput"/>)"
			R"(<select control="liveInput" data-i18n-title="inspector.liveInput"/></div>)"
			R"(</div></div>)"
			// The chord track's own settings (reference manual pp. 1329, 1333-1335).
			R"(<div class="inspector-section" data-i18n-help="help.inspector.chordTrack" section="chordTrack" data-i18n-label="inspector.section.chordTrack">)"
			R"(<button class="section-header" data-i18n="inspector.section.chordTrack"/><div class="section-body">)"
			R"(<div class="inspector-buttons">)"
			R"(<button type="toggle" class="toggle text" control="chordAdaptiveVoicings" data-i18n-title="inspector.adaptiveVoicings")"
			R"( data-i18n="inspector.adaptive"/>)"
			R"(<button type="toggle" class="toggle text" control="chordAutomaticScales" data-i18n-title="inspector.automaticScales")"
			R"( data-i18n="chordTrack.scales"/>)"
			R"(<button type="toggle" class="toggle text" control="chordAcousticFeedback" data-i18n-title="inspector.acousticFeedback")"
			R"( data-i18n="inspector.feedback"/></div>)"
			R"(<div class="inspector-row" row="chordVoicingLibrary"><span class="inspector-label" data-i18n="chordTrack.voicings"/>)"
			R"(<select control="chordVoicingLibrary" data-i18n-title="inspector.voicingLibrary"/></div>)"
			R"(<div class="inspector-row" row="chordVoicingStyle"><span class="inspector-label" data-i18n="inspector.subset"/>)"
			R"(<select control="chordVoicingStyle" data-i18n-title="inspector.voicingLibrarySubset"/></div>)"
			R"(<div class="inspector-row" row="chordOctaveOffset"><span class="inspector-label" data-i18n="inspector.octave"/>)"
			R"(<valuefield control="chordOctaveOffset" min="-3" max="3" default="0" step="1" decimals="0")"
			R"( data-i18n-title="chordPads.octaveOffset"/></div>)"
			// The Custom Voicing panel's piano options and range (p. 1335).
			R"(<div class="inspector-buttons" row="chordPianoOptions">)"
			R"(<button type="toggle" class="toggle text" control="chordAddRoot" data-i18n-title="inspector.addRootNote" data-i18n="inspector.root"/>)"
			R"(<button type="toggle" class="toggle text" control="chordDuplicateRoot" data-i18n-title="inspector.duplicateRoot" data-i18n="inspector.duplicateRootShort"/>)"
			R"(<button type="toggle" class="toggle text" control="chordFattenUp" data-i18n-title="inspector.fattenUp" data-i18n="inspector.fattenUpShort"/></div>)"
			R"(<div class="inspector-row" row="chordLowestRoot"><span class="inspector-label" data-i18n="inspector.lowestRoot"/>)"
			R"(<valuefield control="chordLowestRoot" min="0" max="127" default="36" step="1" decimals="0")"
			R"( data-i18n-title="inspector.lowestRootNote"/></div>)"
			R"(<div class="inspector-row" row="chordLowest"><span class="inspector-label" data-i18n="inspector.lowest"/>)"
			R"(<valuefield control="chordLowest" min="0" max="115" default="52" step="1" decimals="0")"
			R"( data-i18n-title="inspector.lowestNote"/></div>)"
			R"(<div class="inspector-row" row="chordHighest"><span class="inspector-label" data-i18n="inspector.highest"/>)"
			R"(<valuefield control="chordHighest" min="12" max="127" default="84" step="1" decimals="0")"
			R"( data-i18n-title="inspector.highestNote"/></div>)"
			R"(<div class="inspector-row" row="chordShift"><span class="inspector-label" data-i18n="inspector.shift"/>)"
			R"(<valuefield control="chordShift" min="-480" max="480" default="0" step="1" decimals="0")"
			R"( data-i18n-title="inspector.shiftChords"/></div>)"
			R"(</div></div>)"
			// The arranger track's (reference manual pp. 405, 410-411, docs/features/arranger.md): Open Arranger Editor
			// beside its header, the Current Arranger Chain and Arranger Events lists, which showArranger fills, and
			// Jump Mode.
			R"(<div class="inspector-section" data-i18n-help="help.inspector.arranger" section="arranger" data-i18n-label="inspector.section.arranger">)"
			R"(<div class="inspector-section-title"><button class="section-header" data-i18n="inspector.section.arranger"/>)"
			R"(<button class="inspector-arranger-editor" data-i18n-title="trackControls.control.arrangerEditor" data-i18n="trackControls.arrangerEditorShort"/></div>)"
			R"(<div class="section-body"><div class="inspector-list-title" data-i18n="inspector.currentChain"/>)"
			R"(<div class="inspector-arranger-steps" contextmenu="inspector-arranger-step-menu"/>)"
			R"(<div class="inspector-list-title" data-i18n="inspector.arrangerEvents"/>)"
			R"(<div class="inspector-arranger-events" contextmenu=""/>)"
			R"(<div class="inspector-row" row="arrangerJumpMode"><span class="inspector-label" data-i18n="inspector.jumpMode"/>)"
			R"(<select control="arrangerJumpMode" data-i18n-title="arrangerEditor.jumpModeTip"/></div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.articulations" section="articulations" data-i18n-label="inspector.section.articulations">)"
			R"(<button class="section-header" data-i18n="inspector.section.articulations"/><div class="section-body">)"
			R"(<div class="inspector-row" row="articulationMap"><span class="inspector-label" data-i18n="inspector.map"/>)"
			R"(<select control="articulationMap" data-i18n-title="inspector.activeMap"/></div>)"
			R"(<div class="inspector-buttons"><button class="inspector-articulation-setup")"
			R"( data-i18n-title="inspector.articulationSetup" data-i18n="inspector.setup"/></div>)"
			R"(</div></div>)"
			// The track's versions (reference manual pp. 231-232, docs/features/track-versions.md), which the commands
			// change on every selected track.
			R"(<div class="inspector-section" data-i18n-help="help.inspector.trackVersions" section="trackVersions" data-i18n-label="inspector.section.trackVersions">)"
			R"(<button class="section-header" data-i18n="inspector.section.trackVersions"/><div class="section-body">)"
			R"(<div class="inspector-row" row="versionName"><span class="inspector-label" data-i18n="common.name"/>)"
			R"(<textdisplay class="display" control="versionName" data-i18n-user="" )"
			R"(data-i18n-title="inspector.versionName"/></div>)"
			R"(<div class="inspector-row" row="versionId"><span class="inspector-label" data-i18n="inspector.versionId"/>)"
			R"(<span class="inspector-version-id"/><span class="inspector-version-indicator")"
			R"( data-i18n-title="inspector.moreThanOneVersion">+</span></div>)"
			R"(<div class="inspector-versions" data-i18n-user=""/>)"
			R"(<div class="inspector-buttons">)"
			R"(<button class="inspector-version-add" data-i18n-title="inspector.addVersion" data-i18n="inspector.newVersion"/>)"
			R"(<button class="inspector-version-duplicate" data-i18n-title="inspector.duplicateVersion" data-i18n="inspector.duplicate"/>)"
			R"(<button class="inspector-version-remove" data-i18n-title="inspector.deleteVersion" data-i18n="common.delete"/>)"
			R"(</div>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.layers" section="layers" data-i18n-label="inspector.section.layers">)"
			R"(<button class="section-header" data-i18n="inspector.section.layers"/><div class="section-body">)"
			R"(<div class="inspector-layers"/><div class="inspector-buttons">)"
			R"(<button class="inspector-layer-add" data-i18n-title="inspector.addLayerTip" data-i18n="inspector.addLayer"/>)"
			R"(<button class="inspector-layers-create")"
			R"( data-i18n-title="inspector.createLayersTip" data-i18n="common.create"/>)"
			R"(</div></div></div>)"
			// The signature track's (reference manual pp. 183, 321, docs/features/signature-track.md): a row per time
			// signature event with its click pattern, which a double click opens the Click Pattern Editor on.
			R"(<div class="inspector-section" data-i18n-help="help.inspector.signature" section="signature" data-i18n-label="inspector.section.signature">)"
			R"(<button class="section-header" data-i18n="inspector.section.signature"/><div class="section-body">)"
			R"(<div class="inspector-list-title" data-i18n="inspector.signatureEvents"/>)"
			R"(<div class="inspector-signature-events"/>)"
			R"(</div></div>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.inserts" section="inserts" data-i18n-label="inserts.title"/>)"
			R"(<div class="inspector-section" data-i18n-help="help.inspector.notepad" section="notepad" data-i18n-label="inspector.section.notepad">)"
			R"(<button class="section-header" data-i18n="inspector.section.notepad"/><div class="section-body">)"
			R"(<textarea class="notepad" rows="5"/></div></div>)"
			R"(</div>)";

		using widgets::Options;

		// The MIDI modifiers (pp. 1099-1102): their controls are named after the channel's modifiers in channel.set,
		// "modifiers-" then the key, separated by dashes, with the index of a pair and the field of a generator or
		// range.
		Options randomTargets(const StringTable& strings)
		{
			return {{"off", strings.text("common.off")}, {"position", strings.text("inspector.position")},
				{"pitch", strings.text("inspector.pitch")}, {"velocity", strings.text("inspector.velocity")},
				{"length", strings.text("inspector.length")}};
		}

		Options rangeTargets(const StringTable& strings)
		{
			return {{"off", strings.text("common.off")}, {"velocityLimit", strings.text("inspector.velocityLimit")},
				{"velocityFilter", strings.text("inspector.velocityFilter")},
				{"noteLimit", strings.text("inspector.noteLimit")},
				{"noteFilter", strings.text("inspector.noteFilter")}};
		}

		// The names of the common expressions (p. 1300), in the engine's order.
		constexpr std::array<const char*, 7> g_expressionIds = {{"inspector.expression.volume",
			"inspector.expression.pan", "inspector.expression.tuning", "inspector.expression.vibrato",
			"inspector.expression.expression", "inspector.expression.brightness", "inspector.expression.pressure"}};

		struct VoicingStyle
		{
			const char* value;
			const char* text;
		};

		// The piano library's voicing styles (reference manual p. 1333).
		constexpr std::array<VoicingStyle, 6> g_pianoStyles = {
			{{"triads", "inspector.styleTriads"}, {"triadsMaj9", "inspector.styleTriadsMaj9"},
				{"triadsMaj9Min9", "inspector.styleTriadsMaj9Min9"}, {"fourNote", "inspector.styleFourNote"},
				{"fourNoteOpen", "inspector.styleFourNoteOpen"}, {"fiveNote", "inspector.styleFiveNote"}}};

		// Random positions and lengths show in ticks of 480 to a quarter note, as the reference's do; the engine's
		// are finer.
		constexpr int64_t g_ticksPerShownTick = time::g_ticksPerQuarter / 480;

		// A modifiers or range field, whose tooltip is its label's text, which the caller takes from the table.
		std::string integerField(
			const std::string& control, int min, int max, int value, const std::string& title = std::string())
		{
			return R"(<valuefield control="modifiers-)" + control + R"(" min=")" + std::to_string(min) + R"(" max=")" +
				std::to_string(max) + R"(" default=")" + std::to_string(value) + R"(" step="1" decimals="0")" +
				(title.empty() ? std::string() : R"( title=")" + Rml::StringUtilities::EncodeRml(title) + '"') + "/>";
		}

		// A row's label, which the caller takes from the table.
		std::string row(const std::string& name, const std::string& label, const std::string& controls)
		{
			return R"(<div class="inspector-row" row=")" + name + R"("><span class="inspector-label">)" +
				Rml::StringUtilities::EncodeRml(label) + "</span>" + controls + "</div>";
		}

		std::string modifiersRml(const StringTable& strings)
		{
			std::string rml =
				R"(<button class="section-header" data-i18n="inspector.section.modifiers"/><div class="section-body">)"
				R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass")"
				R"( control="modifiers-bypass" data-i18n-title="inspector.bypassModifiers" data-i18n="mixer.bypass"/>)"
				R"(</div>)";
			rml += row("transpose", strings.text("inspector.transpose"), integerField("transpose", -127, 127, 0));
			rml += row(
				"velocityShift", strings.text("inspector.velocityShift"), integerField("velocityShift", -127, 127, 0));
			rml += row("velocityCompression", strings.text("inspector.velocityCompression"),
				integerField("velocityCompression-0", 1, 16, 1, strings.text("inspector.numerator")) +
					integerField("velocityCompression-1", 1, 16, 1, strings.text("inspector.denominator")));
			rml += row("lengthCompression", strings.text("inspector.lengthCompression"),
				integerField("lengthCompression-0", 1, 16, 1, strings.text("inspector.numerator")) +
					integerField("lengthCompression-1", 1, 16, 1, strings.text("inspector.denominator")));
			for (const char* kind : {"random", "range"})
				for (int i = 0; i < 2; ++i)
				{
					const bool random = kind == std::string("random");
					const std::string name = std::string(kind) + "-" + std::to_string(i);
					const std::string label = strings.text(random ? "inspector.randomTarget" : "inspector.rangeTarget",
						{{"number", std::to_string(i + 1)}});
					const int low = random ? -127 : 0; // ranges: velocities or pitches
					std::string select = R"(<select control="modifiers-)";
					select += name;
					select += R"(-target" title=")";
					select += Rml::StringUtilities::EncodeRml(strings.text("inspector.target", {{"name", label}}));
					select += R"("/>)";
					rml += row(name, label, select);
					// The two numbers have no label of their own: the row keeps its empty label, so that they start in
					// the column that every row shares (#3170).
					rml += row(name + "-values", "",
						integerField(name + "-minimum", low, 127, 0, strings.text("inspector.minimum")) +
							integerField(
								name + "-maximum", low, 127, random ? 0 : 127, strings.text("inspector.maximum")));
				}
			rml += R"(<div class="inspector-list-title">)" +
				Rml::StringUtilities::EncodeRml(strings.text("inspector.hermodeTuning")) + "</div>";
			rml +=
				R"(<div class="inspector-buttons">)"
				R"(<button type="toggle" class="toggle text" control="modifiers-applyTuning" data-i18n="inspector.applyTuning"/>)"
				R"(<button type="toggle" class="toggle text" control="modifiers-useForAnalysis" data-i18n="inspector.useForAnalysis"/>)"
				R"(</div>)";
			return rml + "</div>";
		}

		std::string expressionLabel(
			size_t index, const ControllerNames& names, const std::string& device, const StringTable& strings)
		{
			const size_t firstController = plugin::expressionId(plugin::NoteExpression::MidiControlFirst);
			if (index >= firstController)
				return names.label("controller", static_cast<int>(index - firstController), device, false);
			if (index == plugin::expressionId(plugin::NoteExpression::MidiPitchBend))
				return strings.text("inspector.pitchbend");
			if (index == plugin::expressionId(plugin::NoteExpression::MidiPolyPressure))
				return strings.text("inspector.polyPressure");
			if (std::string_view(engine::g_pointExpressionNames.at(index)) == "aftertouch")
				return strings.text("inspector.aftertouch");
			return index < g_expressionIds.size() ? strings.text(g_expressionIds.at(index))
												  : std::string(engine::g_pointExpressionNames.at(index));
		}

		// The Note Expression section (pp. 1300-1302, #1513): its bypass, a row per expression with its visibility
		// (#2120) and its input's short name (the In column), of which a click selects one, that one's Parameter
		// Details: its Parameter Color (#2120), a color of the project's color set, its input (Input), MIDI Learn, and
		// its range (Max. Value and Min. Value), and the Global section's switches and Show Additional Functions.
		std::string noteExpressionRml(const ControllerNames& names, const StringTable& strings)
		{
			std::string rml =
				R"(<button class="section-header" data-i18n="inspector.section.noteExpression"/><div class="section-body">)"
				R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass")"
				R"( control="noteExpression-bypass" data-i18n-title="inspector.bypassNoteExpression" )"
				R"(data-i18n="mixer.bypass"/></div>)"
				R"(<div class="inspector-expression-list">)";
			for (size_t i = 0; i < engine::g_pointExpressionNames.size(); ++i)
			{
				// A controller expression is named by the MIDI controller names, as "CC 0": user data.
				const bool controller = i >= plugin::expressionId(plugin::NoteExpression::MidiControlFirst);
				rml += R"(<div class="inspector-row list-item" expression=")" + std::to_string(i) +
					R"("><button type="toggle" class="toggle" control="noteExpression-visible" )"
					R"(data-i18n-title="inspector.visibility"/>)"
					R"(<span class="expression-in"/><span class="expression-name)" +
					(controller ? R"(" data-i18n-user="")" : std::string()) + R"(">)" +
					Rml::StringUtilities::EncodeRml(expressionLabel(i, names, "", strings)) + "</span></div>";
			}
			rml += R"(</div><div class="inspector-list-title" data-i18n="inspector.parameterDetails"/>)";
			rml += row("expressionColor", strings.text("panelEditor.color"),
				R"(<span class="color-swatch"/><select control="noteExpression-color" )"
				R"(data-i18n-title="inspector.parameterColor"/>)");
			rml += row("expressionInput", strings.text("inspector.input"),
				R"(<select control="noteExpression-input" data-i18n-title="inspector.input"/>)");
			rml += R"(<div class="inspector-buttons"><button type="toggle" class="toggle text")"
				   R"( control="noteExpression-learn" data-i18n-title="inspector.midiLearn" )"
				   R"(data-i18n="inspector.learn"/></div>)";
			for (const char* each : {"max", "min"})
			{
				const std::string end = each;
				const std::string id = end == "max" ? "inspector.maxValue" : "inspector.minValue";
				std::string field = R"(<valuefield control="noteExpression-)";
				field += end;
				field += R"(" step="0.01" decimals="2" title=")";
				field += Rml::StringUtilities::EncodeRml(strings.text(id));
				field += R"("/>)";
				rml += row("expression-" + end, strings.text(end == "max" ? "inspector.max" : "inspector.min"), field);
			}
			// The Global section (p. 1302): Record MIDI as Note Exp., Overdub Note Exp. and Latch Buffer (#1515).
			rml += R"(<div class="inspector-list-title" data-i18n="inspector.global"/><div class="inspector-buttons">)"
				   R"(<button type="toggle" class="toggle text" control="noteExpression-recordMidi")"
				   R"( data-i18n-title="inspector.recordNoteExpression" data-i18n="inspector.midiShort"/>)"
				   R"(<button type="toggle" class="toggle text" control="noteExpression-overdub")"
				   R"( data-i18n-title="inspector.overdubNoteExpression" data-i18n="inspector.overdubShort"/>)"
				   R"(</div><div class="inspector-buttons">)"
				   R"(<button type="toggle" class="toggle text" control="noteExpression-latchBuffer")"
				   R"( data-i18n-title="inspector.latchBuffer" data-i18n="inspector.latchShort"/>)"
				   R"(<button class="inspector-latch-reset" data-i18n-title="inspector.resetLatch" )"
				   R"(data-i18n="inspector.resetShort"/></div>)";
			return rml +
				R"(<div class="inspector-buttons">)"
				R"(<button class="inspector-expression-functions" data-i18n-title="inspector.showFunctions" )"
				R"(data-i18n="inspector.functions"/></div></div>)";
		}

		// An expression's input as the In column shows it: PB, AT, PP or a controller's number (p. 1304).
		std::string inputShort(const std::string& input, const StringTable& strings)
		{
			if (input == "pitchBend")
				return strings.text("inspector.pitchBendShort");
			if (input == "aftertouch")
				return strings.text("inspector.aftertouchShort");
			if (input == "polyPressure")
				return strings.text("inspector.polyPressureShort");
			return input.rfind("cc", 0) == 0 ? input.substr(2) : "";
		}

		// The inputs Input offers: the controllers but those the MIDI Controller Setup hides (#2120, p. 1302), and the
		// input set.
		Options expressionInputs(const std::bitset<128>& hidden, const std::string& input, const ControllerNames& names,
			const std::string& device, const StringTable& strings)
		{
			Options options = {{"none", strings.text("common.off")}, {"pitchBend", strings.text("inspector.pitchbend")},
				{"aftertouch", strings.text("inspector.aftertouch")},
				{"polyPressure", strings.text("inspector.polyPressure")}};
			for (size_t number = 0; number < hidden.size(); ++number)
				if (const std::string value = "cc" + std::to_string(number); !hidden.test(number) || value == input)
					options.emplace_back(value, names.label("controller", static_cast<int>(number), device, false));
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
		std::string quickControlsRml(const StringTable& strings)
		{
			// Read and Write for the assigned parameters' automation (p. 1007), and QC Learn Mode (p. 1009).
			std::string rml =
				R"(<button class="section-header" data-i18n="inspector.section.quickControls"/><div class="section-body">)"
				R"(<div class="inspector-buttons"><button type="toggle" class="toggle automation-read")"
				R"( control="quickControls-read" data-i18n-title="trackControls.control.read">)"
				R"(<svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
				R"(<button type="toggle" class="toggle automation-write" control="quickControls-write")"
				R"( data-i18n-title="trackControls.control.write"><svg class="icon" src="../icons/track-write-automation.svg"/>)"
				R"(</button><button type="toggle" class="toggle text" control="quickControls-learn")"
				R"( data-i18n-title="inspector.qcLearnMode" data-i18n="inspector.learn"/></div>)";
			for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
			{
				rml += R"(<div class="inspector-row quick-control" slot=")" + std::to_string(slot) +
					R"(">)"
					R"(<select control="quickControl-)" +
					std::to_string(slot) + R"(" title=")" +
					Rml::StringUtilities::EncodeRml(
						strings.text("inspector.quickControl", {{"number", std::to_string(slot + 1)}})) +
					R"("/>)"
					R"(<div class="quick-control-value" slot=")" +
					std::to_string(slot) + R"("/></div>)";
			}
			return rml + "</div>";
		}

		// The MIDI Inserts and MIDI Sends sections (pp. 1104-1106): their controls are named after the channel's
		// midiInserts and midiSends in channel.set, the section, then the slot's index and its field or "parameter-"
		// and a parameter's key ("midiInserts-0-effect", "midiSends-1-parameter-rate"), or the section's own field
		// ("midiInserts-bypass", "midiInserts-divider", "midiSends-pre"). Each slot has the control panel of its effect
		// below it, which its edit button opens and closes. The inserts have the divider between their slots too, a
		// line in a grip at each of its five places, shown at the one it is at, which is dragged to another (p. 1105).
		std::string midiEffectsRml(bool sends, const StringTable& strings)
		{
			const std::string section = sends ? "midiSends" : "midiInserts";
			const auto text = [&strings](const char* id) { return Rml::StringUtilities::EncodeRml(strings.text(id)); };
			std::string rml = R"(<button class="section-header">)" +
				text(sends ? "inspector.section.midiSends" : "inspector.section.midiInserts") +
				R"(</button><div class="section-body">)";
			rml += R"(<div class="inspector-buttons"><button type="toggle" class="toggle text bypass" control=")" +
				section + R"(-bypass" title=")" +
				text(sends ? "inspector.bypassMidiSends" : "inspector.bypassMidiInserts") + R"(">)" +
				text("mixer.bypass") + "</button>";
			if (sends)
				rml += R"(<button type="toggle" class="toggle text" control="midiSends-pre")"
					   R"( data-i18n-title="inspector.midiSendsPre" data-i18n="mixer.preShort"/>)";
			rml += "</div>";
			if (!sends)
				rml += row("divider", strings.text("inspector.divider"),
					R"(<select control="midiInserts-divider" data-i18n-title="inspector.dividerTip"/>)");
			const auto divider = [](size_t gap)
			{
				return R"(<div class="midi-divider" gap=")" + std::to_string(gap) +
					R"(" data-i18n-title="inspector.dividerDragTip"><div class="midi-divider-line"/></div>)";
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
				rml += R"(-on" data-i18n-title="inspector.activate">)";
				rml += std::to_string(slot + 1);
				rml += R"(</button><select control=")";
				rml += name;
				rml += R"(-effect" data-i18n-title="inspector.selectEffectType"/><button class="midi-effect-edit" )";
				rml += R"(title=")";
				rml += text(sends ? "inspector.openSendEditor" : "inspector.openInsertEditor");
				rml += R"(">)";
				rml += text(sends ? "inspector.sendEditorShort" : "inspector.insertEditorShort");
				rml += R"(</button></div>)";
				if (sends)
					rml += row("output", strings.text("inspector.output"),
						R"(<select control=")" + name + R"(-output" data-i18n-title="inspector.sendOutput"/>)");
				rml += R"(<div class="midi-effect-panel"/></div>)";
			}
			if (!sends)
				rml += divider(4);
			return rml + "</div>";
		}

		// A MIDI effect's parameter row: the parameter's name is the effect's own, so it stays as it is.
		std::string parameterRow(const std::string& key, const std::string& label, const std::string& controls)
		{
			return R"(<div class="inspector-row" row=")" + key +
				R"(" data-i18n-user=""><span class="inspector-label">)" + label + "</span>" + controls + "</div>";
		}

		// The chord generator's chords of single keys (reference manual p. 1336): a keyboard from C1 to C5, whose keys
		// with a chord are lit, where chord events are dropped, and the button that takes the chords away.
		constexpr int g_effectKeysLow = 36;
		constexpr int g_effectKeys = 49;
		constexpr int g_effectKeyDefault = 60; // for chord events dropped beside the keyboard

		std::string effectKeysRml(const std::string& slot, const StringTable& strings)
		{
			return R"(<div class="chord-pads-keyboard midi-effect-keys" data-i18n-user="">)" +
				chordassistant::keysRml(g_effectKeysLow, g_effectKeys) +
				R"(</div><button class="midi-effect-clear" section-slot=")" + slot + R"(" title=")" +
				Rml::StringUtilities::EncodeRml(strings.text("inspector.removeKeyChordsTip")) + R"(">)" +
				Rml::StringUtilities::EncodeRml(strings.text("inspector.removeKeyChords")) + "</button>";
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
					rml += parameterRow(key, label, field);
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
				rml += parameterRow(key, label, field);
			}
			return rml;
		}

		// The channel's setting that a control changes, as modulationTarget takes it: its param, or its control name.
		std::string modulatedParam(const Rml::Element& control)
		{
			if (control.HasAttribute("param"))
				return control.GetAttribute<Rml::String>("param", "");
			auto name = control.GetAttribute<Rml::String>("control", "");
			const std::string send = "send-";
			const std::string level = "-level";
			if (name.rfind(send, 0) == 0 && name.size() > send.size() + level.size() && text::endsWith(name, level))
				return "sends." + name.substr(send.size(), name.size() - send.size() - level.size()) + ".level";
			return name;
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

		// A value field's unit attribute: note names for a pitch range, none for numbers.
		void setNoteUnit(Rml::Element& element, bool note)
		{
			if (note)
			{
				if (element.GetAttribute<Rml::String>("unit", "") != "note")
					element.SetAttribute("unit", "note");
			}
			else if (element.HasAttribute("unit"))
			{
				element.RemoveAttribute("unit");
			}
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

		void setDisabled(Rml::Element& element, bool disabled)
		{
			if (disabled == element.HasAttribute("disabled"))
				return;
			if (disabled)
				element.SetAttribute("disabled", "");
			else
				element.RemoveAttribute("disabled");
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

		// The project's layered instrument that a track is the folder, the source or a layer of, or null.
		const Json* layeredOf(const Json* project, uint64_t track)
		{
			if (project == nullptr || !project->is_object() || !project->contains("layered"))
				return nullptr;
			for (const Json& layered : project->at("layered"))
			{
				const Json& layers = layered.at("layers");
				if (layered.at("folder") == track || layered.at("source") == track ||
					std::any_of(layers.begin(), layers.end(),
						[track](const Json& layer) { return layer.at("track") == track; }))
					return &layered;
			}
			return nullptr;
		}

		// The filter's fields of a layer in the Layered Instrument section, by layered.setLayer's parameters.
		struct LayerField
		{
			const char* key;
			const char* title;
			int minimum;
			int maximum;
			int standard;
		};
		constexpr std::array<LayerField, 5> g_layerFields = {{{"keyLow", "inspector.lowestKey", 0, 127, 0},
			{"keyHigh", "inspector.highestKey", 0, 127, 127}, {"velocityLow", "inspector.lowestVelocity", 1, 127, 1},
			{"velocityHigh", "inspector.highestVelocity", 1, 127, 127},
			{"transpose", "inspector.transpose", -127, 127, 0}}};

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

		std::vector<std::string> stripParamPath(const std::string& param)
		{
			std::vector<std::string> path;
			size_t from = 0;
			while (from <= param.size())
			{
				const size_t dot = std::min(param.find('.', from), param.size());
				path.push_back(param.substr(from, dot - from));
				from = dot + 1;
			}
			return path;
		}

		// A channel strip control's value in the channel's JSON, by its channel.set path (e.g. "eq.bands.1.gain").
		std::optional<Json> stripParamValue(const Json& channel, const std::string& param)
		{
			const Json* value = &channel;
			for (const std::string& key : stripParamPath(param))
			{
				if (value->is_array() && !key.empty() && std::isdigit(static_cast<unsigned char>(key[0])) != 0)
				{
					const size_t index = std::stoul(key) - 1; // EQ bands count from 1
					if (index >= value->size())
						return std::nullopt;
					value = &value->at(index);
				}
				else if (value->is_object() && value->contains(key))
				{
					value = &value->at(key);
				}
				else
				{
					return std::nullopt;
				}
			}
			return *value;
		}

		// The channel.set parameters that set a channel strip control, by its path.
		Json stripParamChange(const std::string& param, Json value)
		{
			const std::vector<std::string> keys = stripParamPath(param);
			for (size_t i = keys.size(); i-- > 0;)
			{
				if (i > 0 && keys[i - 1] == "bands")
				{
					value["band"] = std::stoi(keys[i]);
					value = Json::array({std::move(value)});
					continue;
				}
				value = Json({{keys[i], std::move(value)}});
			}
			return value;
		}

		// A strip control's tooltip, which closes the attribute before it: the text that the caller takes from the
		// table, or the one it filled a message in to, such as an equalizer band's own title with its number.
		std::string stripTitle(const std::string& text)
		{
			return R"(" title=")" + text + '"';
		}

		// Its unit's text comes from the table too, as the mixer's do, so that the field's readout reads as translated
		// data with its tooltip audited.
		std::string stripValueField(const std::string& param, const std::string& title, channelstrip::Range range,
			double step, int decimals, const std::string& unit = std::string())
		{
			const auto number = [](double value) { return widgets::format(static_cast<float>(value)); };
			return R"(<valuefield param=")" + param + stripTitle(title) + R"( min=")" + number(range.minimum) +
				R"(" max=")" + number(range.maximum) + R"(" default=")" + number(range.fallback) + R"(" step=")" +
				number(step) + R"(" decimals=")" + std::to_string(decimals) + '"' +
				(unit.empty() ? std::string() : R"( unit=")" + unit + '"') + "/>";
		}

		std::string stripToggle(
			const std::string& param, const std::string& title, const std::string& label, bool words = false)
		{
			return R"(<button type="toggle" class="toggle)" + std::string(words ? " text" : "") + R"(" param=")" +
				param + stripTitle(title) + ">" + label + "</button>";
		}

		std::string stripSelect(const std::string& param, const std::string& title)
		{
			return R"(<select param=")" + param + stripTitle(title) + R"(/>)";
		}

		std::string stripRow(const std::string& controls)
		{
			return R"(<div class="strip-row">)" + controls + "</div>";
		}

		// The audio channel strip's Pre, Equalizer and Strip sections in the inspector (reference manual pp. 473-488):
		// compact controls with the same channel.set paths as the mixer's sections.
		std::string channelStripSectionRml(const std::string& section, const StringTable& strings)
		{
			const auto text = [&strings](const char* id) { return Rml::StringUtilities::EncodeRml(strings.text(id)); };
			if (section == "pre")
				return R"(<button class="section-header" data-i18n="inspector.section.pre"/><div class="section-body">)" +
					stripRow(stripValueField("pre.gain", text("mixer.preGain"), channelstrip::g_preGain, 0.1, 1,
								 text("preferences.unitDb")) +
						stripToggle("pre.phase", text("mixer.phase"), text("mixer.phaseSymbol"))) +
					stripRow(stripToggle("pre.lowCut.on", text("mixer.lowCutOn"), text("mixer.lowCutShort")) +
						stripSelect("pre.lowCut.slope", text("mixer.lowCutSlope")) +
						stripValueField("pre.lowCut.frequency", text("mixer.lowCutFrequency"),
							channelstrip::g_lowCutFrequency, 10.0, 0, text("mixer.unitHz"))) +
					stripRow(stripToggle("pre.highCut.on", text("mixer.highCutOn"), text("mixer.highCutShort")) +
						stripSelect("pre.highCut.slope", text("mixer.highCutSlope")) +
						stripValueField("pre.highCut.frequency", text("mixer.highCutFrequency"),
							channelstrip::g_highCutFrequency, 10.0, 0, text("mixer.unitHz"))) +
					"</div>";
			if (section == "eq")
			{
				std::string rml =
					R"(<button class="section-header" data-i18n="inspector.section.eq"/><div class="section-body">)" +
					stripRow(stripToggle("eq.bypass", text("mixer.equalizersBypass"), text("mixer.bypass"), true));
				for (int band = 1; band <= 4; ++band)
				{
					const std::string path = "eq.bands." + std::to_string(band) + ".";
					// The band's own titles name it, as the mixer's knobs' do for the only band's settings they have.
					const auto title = [&](const char* id)
					{ return Rml::StringUtilities::EncodeRml(strings.text(id, {{"number", std::to_string(band)}})); };
					// The band's own title names it, and the toggle's text is its number, which needs no translating.
					std::string controls = stripToggle(path + "on", title("inspector.eqBandOn"), std::to_string(band));
					if (band == 1 || band == 4)
						controls += stripSelect(path + "type", title("inspector.eqBandType"));
					controls += stripValueField(path + "frequency", title("inspector.eqBandFrequency"),
						channelstrip::eqFrequency(band), 10.0, 0, text("mixer.unitHz"));
					controls += stripValueField(path + "gain", title("inspector.eqBandGain"), channelstrip::g_eqGain,
						0.1, 1, text("preferences.unitDb"));
					controls +=
						stripValueField(path + "q", title("inspector.eqBandQ"), channelstrip::eqQ(band), 0.1, 2);
					rml += stripRow(controls);
				}
				return rml + "</div>";
			}
			const auto modules = [&text](const char* slot)
			{
				return channelstrip::moduleControls(
					slot,
					[&text](
						const std::string& param, const char* title, channelstrip::Range range, const std::string& unit)
					{
						if (unit == "Hz")
							return stripValueField(param, text(title), range, 10.0, 0, text("mixer.unitHz"));
						if (unit == "ms" && range.minimum < 1.0)
							return stripValueField(param, text(title), range, 0.1, 1, text("preferences.unitMs"));
						if (unit == "ms")
							return stripValueField(param, text(title), range, 1.0, 0, text("preferences.unitMs"));
						if (unit.empty())
							return stripValueField(param, text(title), range, 0.1, 2);
						return unit == "dB"
							? stripValueField(param, text(title), range, 0.5, 1, text("preferences.unitDb"))
							: stripValueField(param, text(title), range, 1.0, 0, unit);
					},
					[&text](const std::string& param, const char* title, const char* label)
					{ return stripToggle(param, text(title), text(label), true); },
					[&text](const std::string& param, const char* title) { return stripSelect(param, text(title)); });
			};
			const auto module = [&strings](engine::StripPlace place, const std::string& controls)
			{ return channelstrip::moduleRml(place, strings, controls); };
			const auto standard = [](const std::string& rml)
			{ return channelstrip::shownWith(rml, "compressor.standard"); };
			if (section == "strip")
				return R"(<button class="section-header" data-i18n="inspector.section.strip"/><div class="section-body">)" +
					module(engine::StripPlace::Gate,
						stripRow(
							stripToggle("strip.gate.on", text("mixer.noiseGate"), text("mixer.noiseGateShort"), true) +
							stripValueField("strip.gate.threshold", text("inspector.gateThreshold"),
								channelstrip::g_gateThreshold, 0.5, 1, text("preferences.unitDb")) +
							stripValueField("strip.gate.range", text("inspector.gateRange"), channelstrip::g_gateRange,
								0.5, 1, text("preferences.unitDb")) +
							stripValueField("strip.gate.attack", text("inspector.gateAttack"),
								channelstrip::g_gateAttack, 0.01, 2, text("preferences.unitMs")) +
							stripValueField("strip.gate.release", text("inspector.gateRelease"),
								channelstrip::g_gateRelease, 1.0, 0, text("preferences.unitMs")) +
							modules("gate"))) +
					module(engine::StripPlace::Compressor,
						stripRow(stripToggle("strip.compressor.on", text("mixer.compressor"),
									 text("mixer.compressorShort"), true) +
							stripSelect("strip.compressor.type", text("channelStrip.compressorType")) +
							standard(
								stripValueField("strip.compressor.threshold", text("inspector.compressorThreshold"),
									channelstrip::g_compressorThreshold, 0.5, 1, text("preferences.unitDb"))) +
							standard(stripValueField("strip.compressor.ratio", text("inspector.compressorRatio"),
								channelstrip::g_compressorRatio, 0.1, 1)) +
							standard(stripValueField("strip.compressor.attack", text("inspector.compressorAttack"),
								channelstrip::g_compressorAttack, 0.1, 1, text("preferences.unitMs"))) +
							standard(stripValueField("strip.compressor.release", text("inspector.compressorRelease"),
								channelstrip::g_compressorRelease, 1.0, 0, text("preferences.unitMs"))) +
							standard(stripValueField("strip.compressor.makeup", text("inspector.compressorMakeup"),
								channelstrip::g_compressorMakeup, 0.1, 1, text("preferences.unitDb"))) +
							modules("compressor"))) +
					channelstrip::equalizerModuleRml(strings) +
					module(engine::StripPlace::Tools,
						stripRow(stripToggle("strip.tools.on", text("channelStrip.tools"),
									 text("channelStrip.toolsShort"), true) +
							stripSelect("strip.tools.type", text("channelStrip.toolsType")) + modules("tools"))) +
					module(engine::StripPlace::Saturation,
						stripRow(stripToggle("strip.saturation.on", text("channelStrip.saturation"),
									 text("channelStrip.saturationShort"), true) +
							stripSelect("strip.saturation.type", text("channelStrip.saturationType")) +
							modules("saturation"))) +
					module(engine::StripPlace::Limiter,
						stripRow(
							stripToggle("strip.limiter.on", text("mixer.limiter"), text("mixer.limiterShort"), true) +
							stripSelect("strip.limiter.type", text("channelStrip.limiterType")) +
							channelstrip::shownWith(
								stripValueField("strip.limiter.threshold", text("inspector.limiterThreshold"),
									channelstrip::g_limiterThreshold, 0.5, 1, text("preferences.unitDb")),
								"limiter.brickwall") +
							channelstrip::shownWith(
								stripValueField("strip.limiter.release", text("inspector.limiterRelease"),
									channelstrip::g_limiterRelease, 1.0, 0, text("preferences.unitMs")),
								"limiter.brickwall") +
							modules("limiter"))) +
					"</div>";
			return {};
		}
	}

	Inspector::Inspector(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
		std::function<void(uint64_t track)> editChannel, std::function<void(uint64_t track)> setupArticulations,
		std::function<void(uint64_t track, bool project)> openInputTransformer, std::function<void()> openArranger,
		std::function<void(uint64_t channel)> openPanner, std::function<void(uint64_t channel)> openConverter)
		: m_binding(binding), m_strings(strings), m_stepOwner(binding.stepOwner("inspector")),
		  m_names(binding, [this] { m_stale = true; }), m_root(root.GetObserverPtr()), m_arrangerDrop(g_arrangerDrop),
		  m_chordDrop(g_chordDrop), m_editChannel(std::move(editChannel)), m_openPanner(std::move(openPanner)),
		  m_openConverter(std::move(openConverter)), m_setupArticulations(std::move(setupArticulations)),
		  m_openInputTransformer(std::move(openInputTransformer)), m_openArranger(std::move(openArranger)),
		  // Another project replaces the edits in progress: the ids they were for may be the new project's too.
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  dropEdits();
				  if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_followDialog.get()))
					  closeDialog(*dialog, "cancel"); // the track it asks about went
				  // The in-place editors closed without an editor.changed, and the new project's ids start again.
				  m_inPlace.clear();
				  m_sendChannel = 0;
				  m_writing.clear();
				  readInPlace();
			  })),
		  m_devicesChanged(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  readColorSettings(values);
				  if (values.contains("plugins.inactiveMidiEffects"))
					  requestMidiEffects();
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
			  })),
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
		  m_automationPlays(binding.on("automation.values", [this](const engine::Event&) { showPlaying(); })),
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
		// The lanes write passes run on: W shows writing while one of the track's lanes does (p. 871).
		const auto writing = [this](const Json& state)
		{
			m_writing = state.at("writingLanes").get<std::set<uint64_t>>();
			m_stale = true;
		};
		m_writingChanged.push_back(
			m_binding.on("automation.writing", [writing](const engine::Event& event) { writing(event.data); }));
		m_binding.send("automation.get", Json::object(),
			[writing, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					writing(result.value);
			});
		// A refused pattern edit, such as while the signature track is locked, shows the event's pattern again.
		m_clickEditor.onRefusal([this] { m_stale = true; });
		// Set up Sections from an empty area (p. 167), in the project window's document; the controls have none.
		root.SetAttribute("contextmenu", "inspector-setup");
		root.SetInnerRML(g_rml);
		m_insertRack = std::make_unique<InsertRack>(
			m_binding, strings, root, "inspector", m_stepOwner, [this] { m_stale = true; });
		m_insertRack->setOpenRemoteControlEditor(m_openRemoteControlEditor);
		for (const char* name : {"pre", "eq", "strip"})
			if (Rml::Element* section = root.QuerySelector(std::string("[section=") + name + "]"))
				section->SetInnerRML(channelStripSectionRml(name, m_strings));
		if (Rml::Element* section = root.QuerySelector("[section=surround]"))
			// The Surround Pan section (reference manual p. 820): the panner's miniature view, where the channel has
			// the surround panner. A double click on it opens the panner's window (p. 815). Where the format converter
			// stands in for the panner, its name takes the miniature's place (pp. 831-835), so that the Channel Panner
			// submenu stays reachable and a double click opens the converter's panel.
			section->SetInnerRML(
				R"(<button class="section-header" data-i18n="inspector.section.surround"/><div class="section-body">)"
				R"(<panner class="inspector-panner"/><div class="inspector-panner-converter")"
				R"( data-i18n="mixer.pannerConverter"/></div>)");
		if (Rml::Element* section = root.QuerySelector("[section=sends]"))
		{
			std::string rml = R"(<button class="section-header" data-i18n="inspector.section.sends"/>)"
							  R"(<div class="section-body">)";
			for (int number = 1; number <= g_sends; ++number)
			{
				const std::string prefix = "send-" + std::to_string(number) + "-";
				rml.append(R"(<div class="audio-send" send=")").append(std::to_string(number));
				rml.append(
					   R"(" contextmenu="inspector-send-menu"><div class="inspector-row"><span class="inspector-label">)")
					.append(std::to_string(number));
				rml.append(R"(</span><select control=")").append(prefix);
				rml += R"(destination" data-i18n-title="mixer.sendDestination"/></div><div class="inspector-row">)";
				rml.append(R"(<button type="toggle" class="toggle text" control=")")
					.append(prefix)
					.append(R"(on" data-i18n="controlRoom.on"/>)");
				rml.append(R"(<button type="toggle" class="toggle text" control=")").append(prefix);
				rml.append(R"(preFader" data-i18n-title="inspector.preFaderTip" data-i18n="mixer.preShort"/>)");
				// Its readout is a number with its unit and it has no tooltip: data, not text to translate.
				rml.append(R"(<valuefield data-i18n-user="" control=")").append(prefix);
				rml += R"(level" scale="volume" min="-144" max="6" default="0" step="0.5" decimals="1" unit="dB"/>)"
					   R"(</div></div>)";
			}
			section->SetInnerRML(rml + "</div>");
		}
		if (Rml::Element* modifiers = root.QuerySelector("[section=modifiers]"))
			modifiers->SetInnerRML(modifiersRml(m_strings));
		for (const bool sends : {false, true})
			if (Rml::Element* section = root.QuerySelector(sends ? "[section=midiSends]" : "[section=midiInserts]"))
				section->SetInnerRML(midiEffectsRml(sends, m_strings));
		if (Rml::Element* section = root.QuerySelector("[section=noteExpression]"))
			section->SetInnerRML(noteExpressionRml(m_names, m_strings));
		if (Rml::Element* section = root.QuerySelector("[section=inserts]"))
			section->SetInnerRML(m_insertRack->sectionRml());
		if (Rml::Element* section = root.QuerySelector("[section=quickControls]"))
			section->SetInnerRML(quickControlsRml(m_strings));
		// The sections' and their controls' texts and help texts (#52, #1869), once every section has its body.
		localize(root, m_strings);
		// A value field's readout is a number with its unit, as "0.0 dB": data, not text to translate. The fields that
		// have no tooltip to audit, the volume, the delay and the sends' levels, are marked where they are built; the
		// channel strip's show their tooltip and take their unit from the table.
		Rml::ElementList controls;
		root.QuerySelectorAll(controls, "[control], [param], textarea");
		for (Rml::Element* control : controls)
			control->SetAttribute(
				"contextmenu", modulationTarget(modulatedParam(*control)).is_null() ? "" : "inspector-parameter-menu");
		// The insert slots' controls open the slot's context menu instead, also within its control panel.
		controls.clear(); // a query adds to the list
		root.QuerySelectorAll(controls, "[section=inserts] [control]");
		for (Rml::Element* control : controls)
			control->SetAttribute("contextmenu", m_insertRack->insertMenuId());
		controls.clear();
		root.QuerySelectorAll(controls, "[section=sends] [control]");
		for (Rml::Element* control : controls)
			control->SetAttribute("contextmenu", "inspector-send-menu");
		controls.clear();
		root.QuerySelectorAll(controls, "[contextmenu=inspector-parameter-menu]");
		for (Rml::Element* control : controls)
			m_modulatedControls.push_back(control->GetObserverPtr());
		// The Current Arranger Chain list's context menu (p. 409) and the Retrospective Recording pop-up menu
		// (pp. 354-356), in the body, so that no container clips them.
		if (Rml::ElementDocument* document = root.GetOwnerDocument())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(
				R"(<menu id="inspector-arranger-step-menu" data-i18n-help="help.inspector.arrangerStepMenu">)"
				R"(<menuitem class="arranger-remove-touched" data-i18n="inspector.removeTouched"/>)"
				R"(<menuitem class="arranger-remove-selected" data-i18n="inspector.removeSelected"/></menu>)"
				R"(<menu id="inspector-retrospective-menu" data-i18n-help="help.inspector.retrospectiveMenu">)"
				R"(<menuitem class="retrospective-linear" data-i18n="inspector.insertLinear"/>)"
				R"(<menuitem class="retrospective-cycle" data-i18n="inspector.insertCycle"/>)"
				R"(<menuitem class="retrospective-empty" data-i18n="inspector.emptyRetrospective"/></menu>)"
				R"(<menu id="inspector-expression-menu" data-i18n-help="help.inspector.expressionMenu">)"
				R"(<menuitem type="toggle" class="expression-used" data-i18n="inspector.onlyUsedExpressions"/>)"
				R"(<menuitem class="expression-all-visible" data-i18n="inspector.allExpressionsVisible"/>)"
				R"(<menuitem class="expression-only-edited" data-i18n="inspector.onlyEditedExpression"/>)"
				R"(<menuitem class="expression-load-inputs" data-i18n="inspector.loadInputAssignment"/>)"
				R"(<menuitem class="expression-save-inputs" data-i18n="inspector.saveInputAssignment"/>)"
				R"(<menuitem class="expression-controller-setup")"
				R"( onclick="gnubase.ui.command{command = 'midi.controllerSetup'}" data-i18n="controllerSetup.title"/>)"
				R"(</menu>)"
				R"(<menu id="inspector-quickcontrols-menu" data-i18n-help="help.inspector.quickControlsMenu">)"
				R"(<menuitem submenu="presets"><span data-i18n="inspector.presets"/><menu class="quickcontrols-presets"/></menuitem>)"
				R"(<menuitem class="quickcontrols-show-automated" data-i18n="inspector.showAutomatedQcs"/>)"
				R"(<menuitem class="quickcontrols-defaults" data-i18n="inspector.defaultQcs"/>)"
				R"(<menuitem class="quickcontrols-remove-all" data-i18n="inspector.removeAllQcs"/>)"
				R"(</menu><menu id="inspector-quickcontrols-targets" data-i18n-help="help.inspector.quickControlsMenu"/><menu id="inspector-send-menu" data-i18n-help="help.inspector.sendMenu">)"
				R"(<menuitem class="send-pre" data-i18n="mixer.moveToPreFader"/>)"
				R"(<menuitem class="send-add-effect" data-i18n="mixer.addEffectTrackToSendMenu"/></menu>)"
				// The Channel Panner submenu (reference manual pp. 831-833), which the Surround Pan section's
				// miniature and the converter's name open.
				R"(<menu id="inspector-panner-menu" data-i18n-help="help.inspector.pannerMenu">)"
				R"(<menuitem channel-panner="panner" data-i18n="mixer.pannerSurround"/>)"
				R"(<menuitem channel-panner="converter" data-i18n="mixer.pannerConverter"/></menu>)"
				R"(<menu id="inspector-parameter-menu"/>)");
			// The menus' own help texts, while they are still in the holder: localize skips the element it starts
			// from, so the <menu> itself would keep no help after it moves out (#1869). The rest of the document
			// is the app's own.
			localize(*holder, m_strings);
			for (Rml::ObserverPtr<Rml::Element>* kept : {&m_stepMenu, &m_retrospectiveMenu, &m_expressionMenu,
					 &m_quickMenu, &m_quickTargetMenu, &m_sendMenu, &m_pannerMenu, &m_parameterMenu})
			{
				Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				menu->AddEventListener(Rml::EventId::Click, this);
				menu->AddEventListener(Rml::EventId::Change, this);
				*kept = menu->GetObserverPtr();
			}
			m_modulatorMenu = std::make_unique<ModulatorMenu>(m_binding, m_strings, *m_parameterMenu.get());
			m_sendModulatorMenu = std::make_unique<ModulatorMenu>(m_binding, m_strings, *m_sendMenu.get());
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
		root.AddEventListener(m_chordDrop, this);                  // and chord events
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
		requestMidiEffects();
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

	void Inspector::showLevels()
	{
		for (const auto& [name, factor] : {std::pair{"volume", 1.0F}, std::pair{"pan", 100.0F}})
			if (Rml::Element* field = m_root->QuerySelector(std::string("valuefield[control=") + name + "]"))
				setAttribute(*field, "value",
					fieldValue(stepKey(m_stepOwner, m_channel.at("id"), name),
						widgets::format(m_binding.playing(m_channel, name).at(name).get<float>() * factor)));
		// A MIDI channel's, which are null until they are set: what the fields' defaults say.
		for (const auto& [name, unset] : {std::pair{"midiVolume", 127.0F}, std::pair{"midiPan", 64.0F}})
			if (Rml::Element* field = m_root->QuerySelector(std::string("valuefield[control=") + name + "]"))
			{
				const Json value = m_binding.playing(m_channel, name).value(name, Json());
				setAttribute(*field, "value",
					fieldValue(stepKey(m_stepOwner, m_channel.at("id"), name),
						widgets::format(value.is_number() ? value.get<float>() : unset)));
			}
		// A click whose command the project read doesn't have yet is in m_channel (show).
		const bool clicked =
			m_binding.shown(stepKey(m_stepOwner, m_channel.at("id"), "choice mute"), m_read) != nullptr;
		if (Rml::Element* button = m_root->QuerySelector("button[control=mute]"))
			checked(*button, (clicked ? m_channel : m_binding.playing(m_channel, "mute")).at("mute").get<bool>());
	}

	void Inspector::showAutomation(const Json& track)
	{
		// As the track list's R and W (reference manual pp. 870-871). A click that the project read lacks shows what it
		// sent (switchAutomation).
		bool any = false;
		bool read = true;
		bool writing = false;
		bool plugins = true;
		for (const Json& lane : m_project->value("automation", Json::array()))
		{
			if (lane.at("track") != m_track)
				continue;
			any = true;
			read = read && lane.value("read", false);
			if (m_writing.count(lane.at("id").get<uint64_t>()) != 0)
			{
				writing = true;
				plugins = plugins && lane.at("target").at("type") == "plugin";
			}
		}
		const auto clicked = [this](const char* name, bool on)
		{
			const Json* shown = m_binding.shown(stepKey(m_stepOwner, m_track, name), m_read);
			return shown != nullptr ? shown->get<bool>() : on;
		};
		if (Rml::Element* button = m_root->QuerySelector("[section=basics] button[control=read]"))
		{
			setClass(*button, "checked", clicked("read", any && read));
			setDisabled(*button, !any); // no automation to read
		}
		if (Rml::Element* button = m_root->QuerySelector("[section=basics] button[control=write]"))
		{
			setClass(*button, "checked", clicked("write", track.value("writeAutomation", false)));
			setClass(*button, "writing", writing);
			setClass(*button, "writing-plugin", writing && plugins);
		}
	}

	void Inspector::switchAutomation(const Rml::Element& button)
	{
		const auto name = button.GetAttribute<Rml::String>("control", "");
		const bool on = !button.IsClassSet("checked");
		Json commands = Json::array();
		if (name == "read")
		{
			// Every automation lane of the track reads, or none does.
			for (const Json& lane : m_project->value("automation", Json::array()))
				if (lane.at("track") == m_track)
					commands.push_back(
						{{"command", "automationLane.set"}, {"parameters", {{"lane", lane.at("id")}, {"read", on}}}});
		}
		else if (button.IsClassSet("writing"))
		{
			m_binding.send("automation.punchOut", {{"track", m_track}}); // it stays write-enabled (pp. 872, 885)
		}
		else
		{
			commands.push_back(
				{{"command", "track.set"}, {"parameters", {{"track", m_track}, {"writeAutomation", on}}}});
		}
		if (commands.empty())
			return;
		sendControlStep(0, stepKey(m_stepOwner, m_track, name), on,
			m_strings.text(name == "read" ? "undo.readAutomation" : "undo.writeAutomation"), std::move(commands));
		m_stale = true;
	}

	void Inspector::showPlaying()
	{
		if (!m_root || !m_channel.is_object())
			return;
		const std::set<std::string>& moved = m_binding.moved(m_channel.at("id").get<uint64_t>());
		const auto any = [&moved](std::initializer_list<const char*> keys)
		{ return std::any_of(keys.begin(), keys.end(), [&moved](const char* key) { return moved.count(key) != 0; }); };
		const bool quick = m_binding.movedSlots(m_quickControls); // maybe of another track's channel
		if (moved.empty() && !quick)
			return;
		m_showing = true; // the controls send a change when their value is set
		if (quick)
			showQuickControls();
		if (any({"volume", "pan", "midiVolume", "midiPan", "mute"}))
			showLevels();
		if (any({"sends"}))
			showSends();
		if (any({"pre", "eq", "strip"}))
			showChannelStrip(m_channel);
		if (any({"pan", "surround", "speakerStates", "channelPanner"}))
			showPanner();
		for (const char* section : {"midiInserts", "midiSends"})
			if (any({section}))
				showMidiEffects(section, m_binding.playing(m_channel, section).at(section));
		m_showing = false;
		if (Rml::Context* context = m_root->GetContext())
			context->RequestNextUpdate(0);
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
		widgets::Options destinations{{"0", m_strings.text("mixer.noDestination")}};
		for (const auto& choice : outputChoices(*m_project, "audio", id, m_strings))
			if (targets.count(std::stoull(choice.first)) != 0)
				destinations.push_back(choice);
		addSideChainChoices(destinations, *m_project, id, m_strings);
		if (m_addEffectTrack)
			destinations.emplace_back("add", m_strings.text("mixer.addEffectTrackToSend"));
		for (int number = 1; number <= g_sends; ++number)
		{
			const Json& send = m_binding.playing(m_channel, "sends").at("sends").at(number - 1);
			for (const std::string field : {"destination", "on", "preFader", "level"})
			{
				const std::string name = "send-" + std::to_string(number) + "-" + field;
				Rml::Element* control = m_root->QuerySelector("[control=" + name + "]");
				if (control == nullptr)
					continue;
				std::string value;
				if (field == "destination")
					value = routeChoice(send);
				else if (field == "level")
					value = widgets::format(send.at(field).get<float>());
				else
					value = send.at(field).get<bool>() ? "1" : "0";
				value = fieldValue(stepKey(m_stepOwner, id, name), std::move(value));
				if (field == "destination")
				{
					widgets::fill(*control, destinations, value);
					// The buses' and channels' names, and the side-chains' tracks, are user data; the fixed entries
					// stay audited.
					widgets::markUserOptions(
						control, [](const std::string& option) { return option != "0" && option != "add"; });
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
		Json change = {{field, value}};
		if (field == "destination")
		{
			shown = value.get<std::string>();
			change = routeFields(shown);
		}
		else if (field == "level")
		{
			shown = widgets::format(value.get<float>());
		}
		else
		{
			shown = value.get<bool>() ? "1" : "0";
		}
		change["send"] = number;
		const Json step = {{"command", "channel.set"},
			{"parameters", {{"channel", channel}, {"sends", Json::array({std::move(change)})}}}};
		sendControlStep(gesture, stepKey(m_stepOwner, channel, "send-" + std::to_string(number) + "-" + field), shown,
			m_strings.text("undo.changeSend"), Json::array({step}));
	}

	void Inspector::changeSend(Rml::Element& control, const Rml::Event& event)
	{
		const Rml::Element* row = control.Closest(".audio-send");
		if (row == nullptr || !m_channel.is_object())
			return;
		const int number = row->GetAttribute<int>("send", 0);
		if (number < 1 || number > g_sends)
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
			value = selected; // an outputChoices value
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

	void Inspector::showChannelStrip(const Json& channel)
	{
		Rml::ElementList controls;
		m_root->QuerySelectorAll(controls, "[section=pre] [param], [section=eq] [param], [section=strip] [param]");
		for (Rml::Element* control : controls)
		{
			const auto param = control->GetAttribute<Rml::String>("param", "");
			const std::optional<Json> value =
				stripParamValue(m_binding.playing(channel, param.substr(0, param.find('.'))), param);
			if (!value.has_value())
				continue;
			if (control->GetTagName() == "select")
				widgets::fill(*control, channelstrip::choices(param, m_strings),
					value->is_string() ? value->get<std::string>() : std::to_string(value->get<int>()));
			else if (control->GetTagName() == "button")
				checked(*control, value->is_boolean() && value->get<bool>());
			else if (value->is_number())
				setAttribute(*control, "value",
					fieldValue(stepKey(m_stepOwner, channel.at("id"), param), widgets::format(value->get<float>())));
		}
		if (Rml::Element* section = m_root->QuerySelector("[section=strip]");
			section != nullptr && channel.contains("strip"))
		{
			channelstrip::showModules(*section, m_binding.playing(channel, "strip").at("strip"), "unavailable");
			if (Rml::Element* header = section->QuerySelector(".section-header"))
				m_insertRack->setStripPresets(*header, channel.at("id").get<uint64_t>()); // pp. 488-489
		}
		if (Rml::Element* header = m_root->QuerySelector("[section=eq] .section-header"); header != nullptr)
			m_insertRack->setEqPresets(*header, channel.at("id").get<uint64_t>()); // p. 481
	}

	void Inspector::changeChannelStrip(Rml::Element& control, const Rml::Event& event)
	{
		if (!m_channel.is_object())
			return;
		const auto param = control.GetAttribute<Rml::String>("param", "");
		if (param.empty())
			return;
		const auto& tag = control.GetTagName();
		Json value;
		if (tag == "button")
		{
			value = event.GetParameter<bool>("value", false);
		}
		else if (tag == "select")
		{
			const auto chosen = event.GetParameter<Rml::String>("value", "");
			value =
				gnubase::text::endsWith(param, ".type") ? Json(chosen) : Json(std::strtol(chosen.c_str(), nullptr, 10));
		}
		else
		{
			value = event.GetParameter<float>("value", 0.0F);
		}
		Json parameters = stripParamChange(param, std::move(value));
		const Json channel = m_channel.at("id");
		parameters["channel"] = channel;
		const Json step = {{"command", "channel.set"}, {"parameters", std::move(parameters)}};
		const std::string key = stepKey(m_stepOwner, channel, param);
		if (tag == "valuefield")
			sendFieldStep(event.GetParameter<int>("gesture", 0), key, event.GetParameter<float>("value", 0.0F),
				m_strings.text("undo.changeChannelStrip"), Json::array({step}));
		else if (tag == "select")
			sendControlStep(0, key, Json(event.GetParameter<Rml::String>("value", "")),
				m_strings.text("undo.changeChannelStrip"), Json::array({step}));
		else
			sendControlStep(0, key, Json(event.GetParameter<bool>("value", false)),
				m_strings.text("undo.changeChannelStrip"), Json::array({step}));
	}

	Inspector::~Inspector()
	{
		// Nothing is saved or renamed any more: the preset dialog goes too.
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_quickPresetDialog.get()))
		{
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_followDialog.get()))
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
		m_modulatorMenu.reset(); // before the menus they are in
		m_sendModulatorMenu.reset();
		for (Rml::Element* menu :
			{m_stepMenu.get(), m_retrospectiveMenu.get(), m_expressionMenu.get(), m_quickMenu.get(),
				m_quickTargetMenu.get(), m_sendMenu.get(), m_pannerMenu.get(), m_parameterMenu.get()})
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
		m_root->RemoveEventListener(m_chordDrop, this);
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

	void Inspector::showPanner()
	{
		if (!m_root || !m_channel.is_object())
			return;
		Rml::Element* section = m_root->QuerySelector("[section=surround]");
		auto* view = dynamic_cast<PannerView*>(m_root->QuerySelector("panner.inspector-panner"));
		if (section == nullptr || view == nullptr)
			return;
		const engine::Panner panner = pannerOf(*m_project, m_channel);
		// The format converter stands in the panner's place where the channel plays it: its name takes the miniature's
		// place, and the Channel Panner submenu (pp. 831-833) stays on whatever the section shows.
		section->SetClass("converter", panner == engine::Panner::Converter);
		const std::string menu = channelPannerChoosable(*m_project, m_channel) ? "inspector-panner-menu" : "";
		for (const char* selector : {"panner.inspector-panner", ".inspector-panner-converter"})
			if (Rml::Element* control = section->QuerySelector(selector))
				control->SetAttribute("contextmenu", menu);
		if (panner != engine::Panner::Surround)
			return;
		if (m_binding.sending(stepKey(m_stepOwner, m_channel.at("id"), "panner")))
			return; // the view stays ahead of the engine while a change waits
		PannerState state;
		if (const auto destination = destinationFormatOf(*m_project, m_channel))
			state.destination = *destination;
		state.stereo = m_channel.at("format").get<std::string>() == "stereo";
		state.objectMode = objectSourceChannel(*m_project, m_channel.at("id").get<uint64_t>());
		state.pan = m_binding.playing(m_channel, "pan").at("pan").get<double>();
		state.settings =
			engine::sectionsFromJson({{"surround", m_binding.playing(m_channel, "surround").at("surround")}}).surround;
		state.speakers = speakerStatesOf(m_channel);
		view->show(state);
	}

	void Inspector::checkPannerMenu()
	{
		if (!m_channel.is_object() || !m_pannerMenu)
			return;
		const std::string chosen = m_channel.value("channelPanner", std::string("panner"));
		Rml::ElementList items;
		m_pannerMenu->QuerySelectorAll(items, "[channel-panner]");
		for (Rml::Element* item : items)
		{
			if (item->GetAttribute<Rml::String>("channel-panner", "") == chosen)
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		}
	}

	void Inspector::changePanner(const Rml::Event& event)
	{
		if (!m_channel.is_object())
			return;
		Json parameters = pannerChangeParameters({m_channel.at("id").get<uint64_t>()}, event);
		Json shown = Json::object();
		if (parameters.contains("pan"))
			shown["pan"] = parameters.at("pan");
		if (const auto surround = parameters.find("surround"); surround != parameters.end())
			for (const auto& [axis, value] : surround->items())
				shown[axis] = value;
		const std::string key = stepKey(m_stepOwner, m_channel.at("id"), "panner");
		sendControlStep(event.GetParameter<int>("gesture", 0), key, shown, m_strings.text("undo.panInSurround"),
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}));
	}

	void Inspector::clickSpeaker(Rml::Element& button, const Rml::Event& event)
	{
		if (!m_channel.is_object())
			return;
		const auto name = button.GetAttribute<Rml::String>("speaker", "");
		const bool ctrl = event.GetParameter("ctrl_key", false) || event.GetParameter("meta_key", false);
		const bool shift = event.GetParameter("shift_key", false);
		const bool alt = event.GetParameter("alt_key", false);
		Json speakers =
			speakerClickStates(m_channel, name, destinationFormatOf(*m_project, m_channel), ctrl, shift, alt);
		m_binding.send(
			"channel.set", {{"channel", m_channel.at("id")}, {"speakerStates", std::move(speakers)}}, whenRefused());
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
			m_insertRack->closePanels(); // another channel's slots have other ids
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
		// The tooltips come from the table here rather than from a data-i18n attribute: these lists are built again
		// as the project changes, after the document's own localize pass.
		const auto tooltip = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::map<std::string, std::string> names; // by event id
		std::string events;
		for (const Json& event : arranger.value("events", Json::array()))
		{
			const std::string id = std::to_string(event.at("id").get<uint64_t>());
			const std::string& name = names[id] = Rml::StringUtilities::EncodeRml(event.at("name").get<std::string>());
			events.append(R"(<div class="arranger-row" event=")").append(id);
			events.append(R"("><button class="arranger-trigger" title=")")
				.append(tooltip("inspector.trigger"))
				.append(R"(")");
			events.append(off);
			events.append(R"(>&gt;</button><span class="name" data-i18n-user="">)")
				.append(name)
				.append("</span></div>");
		}
		std::string chain;
		for (size_t index = 0; index < steps.size(); ++index)
		{
			const std::string id = std::to_string(steps[index].at("event").get<uint64_t>());
			chain.append(R"(<div class="arranger-row" step=")").append(std::to_string(index));
			chain.append(R"("><button class="arranger-locate" title=")")
				.append(tooltip("inspector.goToStep"))
				.append(R"(")");
			chain.append(off);
			// Its event's name, which the user gave: data, not text to translate.
			chain.append(R"(>&gt;</button><textdisplay class="name" control="arrangerEventName" event=")").append(id);
			chain.append(R"(" data-i18n-user="" value=")").append(names[id]).append(R"(" disabled=""/>)");
			// Its repeats, which a double click types (p. 409), and its repeat mode (p. 407).
			chain.append(R"(<textdisplay class="repeats" control="arrangerRepeats" title=")")
				.append(tooltip("inspector.repeats"))
				.append(R"(" value=")");
			chain.append(std::to_string(steps[index].at("repeats").get<int>()));
			chain.append(R"("/><select class="mode" control="arrangerMode" title=")")
				.append(tooltip("inspector.repeatMode"))
				.append(R"(">)");
			for (const auto& [mode, label] : g_arrangerModes)
				chain.append(R"(<option value=")")
					.append(mode)
					.append(steps[index].at("mode") == mode ? R"(" selected="">)" : R"(">)")
					.append(Rml::StringUtilities::EncodeRml(m_strings.text(label)))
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
		// Jump Mode's choices (p. 407), as the Arranger Editor offers them.
		if (Rml::Element* select = m_root->QuerySelector("select[control=arrangerJumpMode]"))
			widgets::fill(*select,
				{{"none", m_strings.text("arrangerEditor.jumpNone")},
					{"4bars", m_strings.text("arrangerEditor.jump4Bars")},
					{"2bars", m_strings.text("arrangerEditor.jump2Bars")},
					{"1bar", m_strings.text("arrangerEditor.jump1Bar")},
					{"1beat", m_strings.text("arrangerEditor.jump1Beat")},
					{"end", m_strings.text("arrangerEditor.jumpEnd")}},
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
			rows += R"(<button class="signature-event-pattern" title=")" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inspector.clickPattern")) + R"(">)" +
				clickPatternText(accents) + "</button></div>";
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
		const auto bar = row->GetAttribute<int64_t>("signature-bar", -1);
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
		m_binding.sendState("editor.inPlace", Json::object(),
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
		m_trackType = track != nullptr ? track->at("type").get<std::string>() : std::string();
		const Json* channel = track == nullptr ? nullptr : findIn(m_project, "channels", track->at("channel"));
		m_channel = channel != nullptr ? *channel : Json();
		if (channel != nullptr)
		{
			// Choices belong to channels, including every channel a Shift+Alt input choice changed. The array
			// preserves null choices (Any or Off) through the binding's JSON merge patch.
			const std::string id = channel->at("id").dump();
			for (const char* name : {"input", "midiInput", "midiOutput", "output", "midiChannel", "device", "patch",
					 "instrument", "mute", "recordEnable", "monitor", "latencyCompensation"})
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
		const bool frozenLocked = lockedByFreeze(*m_project, m_track);
		const std::string type = track->at("type").get<std::string>();
		const bool vca = channel != nullptr && type == "vca";            // a VCA fader: a fader and buttons
		const bool audio = channel != nullptr && type != "midi" && !vca; // a MIDI channel has no audio
		// The menu has only Assign to Modulator, so a channel without modulators, such as a VCA fader's, has none.
		const std::string parameterMenu = hasAudio() ? "inspector-parameter-menu" : "";
		for (const Rml::ObserverPtr<Rml::Element>& control : m_modulatedControls)
			if (control && control->GetAttribute<Rml::String>("contextmenu", "") != parameterMenu)
				control->SetAttribute("contextmenu", parameterMenu);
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
		available("[section=pre]", audio);
		available("[section=eq]", audio);
		available("[section=strip]", audio);
		available("[section=inserts]", audio);
		available("[section=sends]", audio);
		available("[section=surround]",
			channel != nullptr &&
				(pannerOf(*m_project, m_channel) == engine::Panner::Surround ||
					pannerOf(*m_project, m_channel) == engine::Panner::Converter));
		const bool noteTrack = channel != nullptr && (type == "midi" || type == "instrument");
		const bool audioTrack = channel != nullptr && type == "audio";
		available("[section=modifiers]", noteTrack);
		available("[section=midiInserts]", noteTrack);
		available("[section=midiSends]", noteTrack);
		available("[section=noteExpression]", noteTrack);
		// Device Panel (pp. 1115-1116): the panels of the MIDI device that a MIDI track names.
		const std::string panelDevice =
			type == "midi" && channel != nullptr ? channel->value("device", std::string()) : "";
		available("[section=devicePanel]", !panelDevice.empty());
		if (Rml::Element* body = element("[section=devicePanel] .section-body"))
			m_devicePanels.show(*body, panelDevice);
		// Quick Controls (pp. 1007-1010, #195): the track types that have a channel.
		available("[section=quickControls]", channel != nullptr);
		// Edit In-Place (p. 1259), checked while the track's in-place editor is open.
		available("button[control=editInPlace]", noteTrack);
		// ASIO Latency Compensation (reference manual pp. 193, 350).
		available("button[control=latencyCompensation]", noteTrack);
		if (Rml::Element* button = element("button[control=editInPlace]"))
		{
			if (m_inPlace.count(m_track) != 0)
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
		// Follow Chord Track (reference manual pp. 1338-1340), while the project has a chord track. Audio tracks follow
		// only in Single Voice mode (p. 1340).
		const Json chords = m_project->value("chords", Json::object());
		available("[section=chords]", (noteTrack || audioTrack) && chords.value("track", 0) != 0);
		if (noteTrack || audioTrack)
		{
			Json follow = {
				{"mode", "off"}, {"voice", "soprano"}, {"voicings", "chordTrack"}, {"master", 0}, {"liveInput", "off"}};
			for (const Json& each : chords.value("follow", Json::array()))
				if (each.at("track") == m_track)
					follow = each;
			const std::string mode = follow.at("mode").get<std::string>();
			m_followSynced = !follow.value("source", Json::array()).empty();
			m_noteTrack = noteTrack;
			const auto fill = [&element](const char* control, const Options& options, const std::string& value)
			{
				if (Rml::Element* select = element("select[control=" + std::string(control) + "]"))
					widgets::fill(*select, options, value);
			};
			fill("followChords",
				audioTrack ? Options{{"off", m_strings.text("common.off")},
								 {"singleVoice", m_strings.text("inspector.singleVoice")}}
						   : Options{{"off", m_strings.text("common.off")},
								 {"chordsAndScales", m_strings.text("chordTrack.chordsAndScales")},
								 {"chords", m_strings.text("chordTrack.chords")},
								 {"scales", m_strings.text("chordTrack.scales")},
								 {"rootNotes", m_strings.text("chordTrack.rootNotes")},
								 {"voicings", m_strings.text("chordTrack.voicings")},
								 {"singleVoice", m_strings.text("inspector.singleVoice")}},
				mode);
			fill("followVoice",
				{{"soprano", m_strings.text("eventColors.voiceSoprano")},
					{"alto", m_strings.text("eventColors.voiceAlto")},
					{"tenor", m_strings.text("eventColors.voiceTenor")},
					{"bass", m_strings.text("eventColors.voiceBass")}},
				follow.at("voice").get<std::string>());
			fill("followVoicings",
				{{"chordTrack", m_strings.text("inspector.section.chordTrack")},
					{"basic", m_strings.text("inspector.libraryBasic")},
					{"piano", m_strings.text("inspector.libraryPiano")},
					{"guitar", m_strings.text("inspector.libraryGuitar")}},
				follow.at("voicings").get<std::string>());
			Options masters = {{"0", m_strings.text("mixer.none")}};
			for (const Json& each : m_project->at("tracks"))
				if ((each.at("type") == "midi" || each.at("type") == "instrument") && each.at("id") != m_track)
					masters.emplace_back(
						std::to_string(each.at("id").get<uint64_t>()), each.at("name").get<std::string>());
			fill("followMaster", masters, std::to_string(follow.at("master").get<uint64_t>()));
			if (Rml::Element* select = element("select[control=followMaster]"))
				widgets::markUserOptions(select, [](const std::string& option) { return option != "0"; });
			fill("liveInput",
				{{"off", m_strings.text("common.off")}, {"chords", m_strings.text("chordTrack.chords")},
					{"scales", m_strings.text("chordTrack.scales")}},
				follow.at("liveInput").get<std::string>());
			available("[row=followVoice]", mode == "singleVoice");
			available("[row=followMaster]", mode == "singleVoice");
			available("[row=liveInput]", noteTrack);
			available("[row=followVoicings]", mode == "voicings" || mode == "singleVoice");
			available("[row=followStartVoicing]", mode == "voicings");
			if (Rml::Element* field = element("valuefield[control=followStartVoicing]"))
				field->SetAttribute("value", std::to_string(follow.value("startVoicing", 0)));
		}
		// The chord track's settings.
		available("[section=chordTrack]", type == "chord");
		if (type == "chord")
		{
			const Json voicing = chords.value("voicing", Json::object());
			const std::string library = voicing.value("library", std::string("basic"));
			if (Rml::Element* select = element("select[control=chordVoicingLibrary]"))
				widgets::fill(*select,
					{{"basic", m_strings.text("inspector.libraryBasic")},
						{"piano", m_strings.text("inspector.libraryPiano")},
						{"guitar", m_strings.text("inspector.libraryGuitar")}},
					library);
			Options styles;
			for (const auto& [value, id] : g_pianoStyles)
				if (library == "piano")
					styles.emplace_back(value, m_strings.text(id));
			if (library == "guitar")
				styles = {{"triads", m_strings.text("inspector.styleTriads")},
					{"fourNote", m_strings.text("inspector.styleFourNote")},
					{"threeString", m_strings.text("inspector.styleThreeString")},
					{"modernJazz", m_strings.text("inspector.styleModernJazz")}};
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
			Options options = {{"0", m_strings.text("inspector.noMap")}};
			for (const Json& map : m_project->value("articulationMaps", Json::array()))
				options.emplace_back(std::to_string(map.at("id").get<uint64_t>()), map.at("name").get<std::string>());
			widgets::fill(*maps, options, std::to_string(track->value("articulationMap", uint64_t{0})));
			widgets::markUserOptions(maps, [](const std::string& option) { return option != "0"; });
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
		available("button[control=lock]", (records && !vca) || type == "group" || type == "effect");
		if (Rml::Element* button = element("button[control=lock]"))
		{
			if (track->value("lock", false))
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
		if (Rml::Element* button = element("button[control=timeBase]"))
		{
			if (track->at("timeBase") == "linear")
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
		available("[row=volume]", audio || vca);
		available("[row=midiVolume]", type == "midi");
		available("[row=midiPan]", type == "midi");
		available("[row=pan]", audio);
		// The track's Delay (reference manual pp. 171-176), which a freeze file has in it.
		const bool delays = type == "audio" || noteTrack;
		available("[row=delay]", delays);
		if (Rml::Element* delay = element("valuefield[control=delay]"); delay != nullptr && delays)
		{
			setAttribute(*delay, "value",
				fieldValue(
					stepKey(m_stepOwner, channel->at("id"), "delay"), widgets::format(channel->value("delay", 0.0F))));
			setDisabled(*delay, frozenLocked);
		}
		available("[row=extension]", type == "audio");
		if (Rml::Element* list = element("select[control=extension]"); list != nullptr && type == "audio")
		{
			const Json& extension = track->at("extension");
			widgets::fill(*list, m_extensions.options(m_strings, extension),
				extension.is_null() ? std::string() : extension.at("plugin").get<std::string>());
		}
		available("[row=input]", type == "audio" || noteTrack);
		// A MIDI track's patch (pp. 1108, 1113): by its device's patches, or by bank and program without one.
		const Json* device = nullptr;
		if (channel != nullptr && type == "midi")
			if (const auto found = m_devices.find(channel->value("device", std::string())); found != m_devices.end())
				device = &*found;
		available("[row=midiChannel]", type == "midi");
		available("[row=device]", type == "midi");
		available("[row=bank]", type == "midi" && device == nullptr);
		available("[row=program]", type == "midi" || type == "instrument");
		available("[row=instrument]", type == "instrument");
		available("[row=inputTransformer]", noteTrack);
		// The track's versions (reference manual pp. 231-232, docs/features/track-versions.md).
		const bool versioned = type == "audio" || type == "instrument" || type == "midi";
		available("[section=trackVersions]", versioned);
		if (versioned)
			showVersions(*track);
		showLayers();
		if (channel != nullptr)
		{
			for (const auto& [control, key] : {std::pair{"record", "recordEnable"}, std::pair{"monitor", "monitor"},
					 std::pair{"latencyCompensation", "latencyCompensation"}})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
				{
					if (channel->value(key, false))
						button->SetAttribute("checked", "");
					else
						button->RemoveAttribute("checked");
					const bool disabled =
						(frozenLocked &&
							(std::string_view(control) == "record" || std::string_view(control) == "monitor" ||
								std::string_view(control) == "latencyCompensation")) ||
						(std::string_view(control) == "latencyCompensation" && !noteTrack);
					if (disabled != button->HasAttribute("disabled"))
					{
						if (disabled)
							button->SetAttribute("disabled", "");
						else
							button->RemoveAttribute("disabled");
					}
				}
			// S and L, which take their clicks themselves (Click), as the mixer's do.
			for (const char* control : {"solo", "listen"})
				if (Rml::Element* button = element("button[control=" + std::string(control) + "]"))
					setClass(*button, "checked", channel->value(control, false));
			if (Rml::Element* solo = element("button[control=solo]"))
				setClass(*solo, "defeated", channel->value("soloDefeat", false));
			available("button[control=listen]", type != "midi"); // MIDI channels have no audio to listen to
			if (Rml::Element* volume = element("valuefield[control=volume]"); volume != nullptr && (audio || vca))
				volume->SetAttribute("max", widgets::format(m_project->value("maxVolume", 6.0F)));
			showLevels();
			showAutomation(*track);
			const auto id = channel->at("id").get<uint64_t>();
			if (Rml::Element* output = element("select[control=output]"))
			{
				Options choices = outputChoices(*m_project, type, id, m_strings);
				std::string value = outputChoice(*channel);
				if (type == "midi")
				{
					const std::string port = channel->value("midiPort", std::string());
					const std::string named = channel->value("device", std::string());
					addOutputPorts(choices, port);
					for (const auto& entry : m_devices.items())
						choices.emplace_back(
							"device:" + entry.key(), m_strings.text("trackList.outputDevice", {{"name", entry.key()}}));
					if (!named.empty() && !m_devices.contains(named))
						choices.emplace_back(
							"device:" + named, m_strings.text("trackList.outputNotInstalled", {{"name", named}}));
					if (!port.empty())
						value = port;
					else if (channel->at("output") == 0 && !named.empty())
						value = "device:" + named;
				}
				widgets::fill(*output, choices, value);
				widgets::markUserOptions(output, [](const std::string& option) { return option != "0"; });
			}
			if (Rml::Element* input = element("select[control=input]"); input != nullptr && type == "audio")
			{
				widgets::fill(*input, inputChoices(*m_project, id, m_strings), inputChoice(*channel));
				widgets::markUserOptions(input, [](const std::string& option) { return option != "0"; });
			}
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
				widgets::Options inputs{{"all", m_strings.text("addTrack.allMidiInputs")},
					{"chordPads", m_strings.text("addTrack.chordPads")},
					{"none", m_strings.text("mixer.notConnected")}};
				inputs.insert(inputs.end(), m_inputPorts.begin(), m_inputPorts.end());
				const std::string midiInput = channel->value("midiInput", std::string("all"));
				if (std::none_of(
						inputs.begin(), inputs.end(), [&](const auto& each) { return each.first == midiInput; }))
					inputs.emplace_back(midiInput, midiInput);
				widgets::fill(*input, inputs, midiInput);
				widgets::markUserOptions(input, [](const std::string& option)
					{ return option != "all" && option != "chordPads" && option != "none"; });
			}
			if (type == "midi")
			{
				// The MIDI channel its patch, MIDI volume and pan go out on (reference manual p. 349): Any or 1-16.
				Options midiChannels{{"any", m_strings.text("inspector.anyChannel")}};
				for (int number = 0; number < 16; ++number)
					midiChannels.emplace_back(std::to_string(number), std::to_string(number + 1));
				const Json midiChannel = channel->value("midiChannel", Json());
				if (Rml::Element* select = element("select[control=midiChannel]"))
				{
					widgets::fill(*select, midiChannels,
						midiChannel.is_number_integer() ? std::to_string(midiChannel.get<int>()) : "any");
					widgets::markUserOptions(select, [](const std::string& option) { return option != "any"; });
				}
				const std::string named = channel->value("device", std::string());
				Options devices{{"", m_strings.text("inspector.noDevice")}};
				for (const auto& [name, value] : m_devices.items())
					devices.emplace_back(name, name);
				if (!named.empty() && device == nullptr)
					devices.emplace_back(named, m_strings.text("trackList.outputNotInstalled", {{"name", named}}));
				if (Rml::Element* select = element("select[control=device]"))
				{
					widgets::fill(*select, devices, named);
					widgets::markUserOptions(select, [](const std::string& option) { return !option.empty(); });
				}
				const Json bank = channel->value("bank", Json());
				if (Rml::Element* program = element("select[control=program]"))
					midipatches::show(*program, m_devices, *channel, m_strings);
				if (Rml::Element* field = element("textdisplay[control=bank]"))
					field->SetAttribute("value",
						bank.is_number_integer() ? std::to_string(bank.get<int>() + 1) : m_strings.text("common.off"));
			}
			if (type == "instrument")
			{
				// A frozen track plays its freeze file: it offers no other sound.
				const bool frozen = !track->value("frozen", Json()).is_null();
				const std::string loaded = channel->value("instrument", std::string());
				if (Rml::Element* select = element("select[control=instrument]"))
				{
					widgets::fill(*select, m_instruments.instruments(m_strings.text("addTrack.noInstrument"), loaded),
						loaded, m_instruments.formats(m_strings));
					widgets::markUserOptions(*select);
					setDisabled(*select, frozen);
				}
				if (Rml::Element* select = element("select[control=program]");
					select != nullptr && InstrumentChoices::external(*channel))
				{
					setDisabled(*select, !m_instruments.showPatches(*select, *channel, m_strings) || frozen);
				}
				else if (select != nullptr)
				{
					auto [programs, program] = m_instruments.programs(*channel);
					programs.front().second = m_strings.text("instrumentPanel.noProgram");
					widgets::fill(*select, programs, program);
					widgets::markUserOptions(select, [](const std::string& option) { return option != "none"; });
					setDisabled(*select, frozen);
				}
				if (Rml::Element* button = element(".inspector-edit-instrument"))
					setDisabled(*button, loaded.empty());
			}
			else if (Rml::Element* select = element("select[control=program]"))
			{
				setDisabled(*select, false);
			}
			// The input transformer (reference manual pp. 1097, 1393): its mode, and Open Panel... while it is on.
			if (Rml::Element* select = element("select[control=inputTransformer]"); select != nullptr && noteTrack)
			{
				const std::string mode = inputTransformerMode(*channel);
				Options modes = {{"off", m_strings.text("common.off")}, {"project", m_strings.text("menu.project")},
					{"track", m_strings.text("inspector.track")}};
				if (mode != "off")
					modes.emplace_back("open", m_strings.text("inspector.openPanel"));
				widgets::fill(*select, modes, mode);
			}
			if (noteTrack && channel->contains("modifiers"))
				showModifiers(channel->at("modifiers"));
			if (noteTrack && channel->contains("midiInserts"))
				for (const char* section : {"midiInserts", "midiSends"})
					showMidiEffects(section, m_binding.playing(*channel, section).at(section));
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
			{
				showSends();
				showChannelStrip(*channel);
				showPanner();
			}

			// The inserts: the channel's plugin slots, with their control panels, bypass and deactivate.
			if (audio)
				if (Rml::Element* section = element("[section=inserts]"))
					m_insertRack->show(*m_project, *channel, *section, m_read);

			// The notepad, unless the user is typing in it.
			auto* notes = rmlui_dynamic_cast<Rml::ElementFormControlTextArea*>(element("textarea.notepad"));
			Rml::Context* context = root.GetContext();
			if (notes != nullptr && (context == nullptr || context->GetFocusElement() != notes))
				notes->SetValue(channel->value("notes", std::string()));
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

	void Inspector::showLayers()
	{
		const auto element = [this](const std::string& selector) { return m_root->QuerySelector(selector); };
		const Json* layered = layeredOf(m_project, m_track);
		const bool instruments = std::any_of(m_selected.begin(), m_selected.end(),
			[this](uint64_t id)
			{
				const Json* track = findIn(m_project, "tracks", id);
				return track != nullptr && track->at("type") == "instrument";
			});
		if (Rml::Element* section = element("[section=layers]"))
			setClass(*section, "unavailable", layered == nullptr && !instruments);
		if (Rml::Element* button = element(".inspector-layers-create"))
			setClass(*button, "unavailable", layered != nullptr);
		if (Rml::Element* button = element(".inspector-layer-add"))
			setClass(*button, "unavailable", layered == nullptr);
		Rml::Element* list = element(".inspector-layers");
		if (list == nullptr)
			return;
		std::string rml;
		const Json layers = layered != nullptr ? layered->at("layers") : Json::array();
		for (const Json& layer : layers)
		{
			const std::string id = layer.at("track").dump();
			const auto field = [this, &id](const LayerField& each)
			{
				std::string field = R"(<valuefield control="layer-)";
				field.append(id).append("-").append(each.key).append(R"(" title=")");
				field.append(Rml::StringUtilities::EncodeRml(m_strings.text(each.title)));
				field.append(R"(" min=")").append(std::to_string(each.minimum));
				field.append(R"(" max=")").append(std::to_string(each.maximum));
				field.append(R"(" default=")").append(std::to_string(each.standard));
				return field.append(R"(" step="1" decimals="0"/>)");
			};
			// A row whose label is the layer's track name, which stays as it is, or a text of the table.
			const auto row = [this, &rml](
								 const std::string& label, const std::string& content, const char* id = nullptr)
			{
				rml.append(id != nullptr
						? R"(<div class="inspector-row"><span class="inspector-label">)"
						: R"(<div class="inspector-row"><span class="inspector-label" data-i18n-user="">)");
				rml.append(id != nullptr ? Rml::StringUtilities::EncodeRml(m_strings.text(id)) : label)
					.append("</span>");
				rml.append(content).append("</div>");
			};
			const Json* track = findIn(m_project, "tracks", layer.at("track"));
			rml.append(R"(<div class="inspector-layer" layer=")").append(id).append(R"(">)");
			row(Rml::StringUtilities::EncodeRml(track != nullptr ? track->at("name").get<std::string>() : ""),
				R"(<button class="inspector-layer-remove" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("inspector.removeLayer")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("common.delete")) + "</button>");
			row("", field(g_layerFields[0]) + field(g_layerFields[1]), "inspector.keys");
			row("", field(g_layerFields[2]) + field(g_layerFields[3]), "inspector.velocity");
			row("", field(g_layerFields[4]), "inspector.transpose");
			std::string channels = R"(<div class="inspector-layer-channels">)";
			for (int channel = 1; channel <= 16; ++channel)
			{
				const std::string number = std::to_string(channel);
				channels.append(R"(<button class="toggle inspector-layer-channel" channel=")").append(number);
				channels.append(R"(" title=")")
					.append(Rml::StringUtilities::EncodeRml(
						m_strings.text("inspector.playsMidiChannel", {{"number", number}})));
				channels.append(R"(">)").append(number);
				channels.append("</button>");
			}
			row("", channels.append("</div>"), "inspector.channels");
			rml += "</div>";
		}
		// The fields stay while only their values change, so that a gesture on one goes on.
		if (list->GetAttribute<Rml::String>("layers", "") != rml)
		{
			list->SetInnerRML(rml);
			list->SetAttribute("layers", rml);
		}
		for (const Json& layer : layers)
		{
			for (const LayerField& each : g_layerFields)
			{
				const std::string control = "layer-" + layer.at("track").dump() + "-" + each.key;
				if (Rml::Element* field = element("valuefield[control=" + control + "]"))
					field->SetAttribute(
						"value", fieldValue(m_stepOwner + control, widgets::format(layer.at(each.key).get<float>())));
			}
			const Json& passing = layer.at("channels");
			Rml::ElementList buttons;
			list->QuerySelectorAll(
				buttons, ".inspector-layer[layer=\"" + layer.at("track").dump() + "\"] .inspector-layer-channel");
			for (Rml::Element* button : buttons)
				setClass(*button, "checked",
					std::find(passing.begin(), passing.end(), button->GetAttribute<int>("channel", 0)) !=
						passing.end());
		}
	}

	void Inspector::createLayered()
	{
		Json layers = Json::array();
		Json parameters = Json::object();
		for (const uint64_t id : m_selected)
		{
			const Json* track = findIn(m_project, "tracks", id);
			if (track == nullptr || layeredOf(m_project, id) != nullptr)
				continue;
			if (track->at("type") == "instrument")
				layers.push_back(id);
			else if (track->at("type") == "midi" && !parameters.contains("source"))
				parameters["source"] = id;
		}
		if (layers.empty())
			return;
		parameters["layers"] = std::move(layers);
		m_binding.send("layered.create", std::move(parameters), whenRefused());
	}

	void Inspector::toggleLayerChannel(uint64_t track, int channel)
	{
		const Json* layered = layeredOf(m_project, m_track);
		if (layered == nullptr)
			return;
		for (const Json& layer : layered->at("layers"))
		{
			if (layer.at("track") != track)
				continue;
			Json channels = Json::array();
			for (const Json& each : layer.at("channels"))
				if (each != channel)
					channels.push_back(each);
			if (channels.size() == layer.at("channels").size())
				channels.push_back(channel);
			else if (channels.empty())
				return; // a layer plays at least one
			m_binding.send("layered.setLayer",
				{{"folder", layered->at("folder")}, {"track", track}, {"channels", std::move(channels)}},
				whenRefused());
			return;
		}
	}

	void Inspector::changeLayer(const std::string& control, const Rml::Event& event)
	{
		const Json* layered = layeredOf(m_project, m_track);
		const size_t dash = control.rfind('-');
		if (layered == nullptr || dash == std::string::npos)
			return;
		const std::string key = control.substr(dash + 1);
		const Json& layers = layered->at("layers");
		const auto layer = std::find_if(layers.begin(), layers.end(), [&control, dash](const Json& each)
			{ return "layer-" + each.at("track").dump() == control.substr(0, dash); });
		if (layer == layers.end())
			return;
		const auto value = std::llround(event.GetParameter<float>("value", 0.0F));
		const int gesture = event.GetParameter<int>("gesture", 0);
		if (gesture == 0 && layer->at(key) == value)
			return;
		Json parameters = {{"folder", layered->at("folder")}, {"track", layer->at("track")}, {key, value}};
		// A range's end that passes the other one takes it along: the one its field shows, as the project shown may not
		// have the last change yet.
		for (const auto& [low, high] : {std::pair{"keyLow", "keyHigh"}, std::pair{"velocityLow", "velocityHigh"}})
		{
			if (key != low && key != high)
				continue;
			const std::string other = key == low ? high : low;
			const Rml::Element* field =
				m_root->QuerySelector("valuefield[control=" + control.substr(0, dash + 1) + other + "]");
			const std::optional<float> shown =
				field != nullptr ? widgets::parse(field->GetAttribute<Rml::String>("value", "")) : std::nullopt;
			if (shown && (key == low ? value > std::llround(*shown) : value < std::llround(*shown)))
				parameters[other] = value;
		}
		sendFieldStep(gesture, m_stepOwner + control, static_cast<float>(value),
			m_strings.text("undo.changeLayerFilter"),
			Json::array({{{"command", "layered.setLayer"}, {"parameters", std::move(parameters)}}}));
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
			if (path[0] == "applyTuning" || path[0] == "useForAnalysis")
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
				widgets::fill(*control, path[0] == "random" ? randomTargets(m_strings) : rangeTargets(m_strings),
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
				else if (path[0] == "range" && (path[2] == "minimum" || path[2] == "maximum"))
				{
					const std::string target = each.at("target").get<std::string>();
					setNoteUnit(*control, target == "noteLimit" || target == "noteFilter");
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
			shorts.at(index) = inputShort(input.at("input").get<std::string>(), m_strings);
			if (index == m_expression)
				selected = input;
		}
		const Json hidden = setup.value("hidden", Json::array());
		// The names of the track's MIDI device go before the global ones (#1870).
		const std::string device = m_channel.is_object() ? m_channel.value("device", std::string()) : std::string();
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
			const std::string name =
				Rml::StringUtilities::EncodeRml((used ? "*" : "") + expressionLabel(index, m_names, device, m_strings));
			if (Rml::Element* label = row->QuerySelector(".expression-name");
				label != nullptr && label->GetInnerRML() != name)
				label->SetInnerRML(name);
			if (Rml::Element* in = row->QuerySelector(".expression-in");
				in != nullptr && index < shorts.size() && in->GetInnerRML() != shorts.at(index))
				in->SetInnerRML(shorts.at(index));
		}
		const auto control = [this](const std::string& name)
		{ return m_root->QuerySelector("[section=noteExpression] [control=noteExpression-" + name + "]"); };
		for (const auto& [name, on] : {std::pair{"bypass", setup.at("bypass") == true}, std::pair{"learn", m_learning},
				 std::pair{"recordMidi", setup.at("recordMidi") == true},
				 std::pair{"overdub", setup.at("overdub") == true},
				 std::pair{"latchBuffer", setup.at("latchBuffer") == true}})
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
		{
			widgets::fill(*input,
				expressionInputs(
					m_hiddenControllers, selected.at("input").get<std::string>(), m_names, device, m_strings),
				selected.at("input").get<std::string>());
			// A controller's number and name come from the MIDI controller names: user data, not text to translate.
			widgets::markUserOptions(input, [](const std::string& option) { return option.rfind("cc", 0) == 0; });
		}
		// Parameter Color (p. 1301): Default, the theme's, or a color of the project's color set, which the swatch
		// shows; a color no longer in the set is listed as it is.
		std::string color;
		for (const Json& each : setup.value("colors", Json::array()))
			if (each.at("type") == engine::g_pointExpressionNames.at(m_expression))
				color = each.at("color").get<std::string>();
		Options colors = {{"", m_strings.text("instrumentPresets.default")}};
		for (const Json& each : m_project->value("colors", Json::array()))
			colors.emplace_back(each.at("color").get<std::string>(), each.at("name").get<std::string>());
		if (std::none_of(colors.begin(), colors.end(), [&color](const auto& option) { return option.first == color; }))
			colors.emplace_back(color, color);
		if (Rml::Element* select = control("color"))
		{
			widgets::fill(*select, colors, color);
			// The color set's names, and a color it no longer has, are user data.
			widgets::markUserOptions(select, [](const std::string& option) { return !option.empty(); });
		}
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
		Options assignments = {{"", m_strings.text("quickControls.noParameter")}};
		for (const Json& parameter : m_quickParameters)
			assignments.emplace_back(parameter.at("target").dump(), parameter.at("name").get<std::string>());
		for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
		{
			const std::string prefix = "quickControl-" + std::to_string(slot);
			const Json item =
				m_binding.playingSlot(slot < m_quickControls.size() ? m_quickControls.at(slot) : Json::object());
			const Json target = item.value("target", Json());
			Options choices = assignments;
			// Another track's parameter (p. 1012) shows with that track's name.
			if (target.is_object() && target.contains("track"))
			{
				const Json* other = findIn(m_project, "tracks", target.at("track"));
				choices.emplace_back(target.dump(),
					m_strings.text("mixer.trackParameter",
						{{"track",
							 other != nullptr ? other->value("name", std::string())
											  : m_strings.text("mixer.removedTrack")},
							{"parameter", item.value("name", m_strings.text("quickControls.noParameter"))}}));
			}
			if (Rml::Element* select = element("select[control=" + prefix + "]"))
			{
				widgets::fill(*select, choices, target.is_null() ? "" : target.dump());
				widgets::markUserOptions(select, [](const std::string& option) { return !option.empty(); });
			}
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
					// A readout with its unit is data, not text to translate.
					rml = R"(<valuefield data-i18n-user="" control=")";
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
					R"(<menuitem class="quickcontrols-save-preset">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("inserts.presetSaveItem")) + "</menuitem>";
				if (!renames.empty())
					rml += R"(<menuitem submenu="rename"><span>)" +
						Rml::StringUtilities::EncodeRml(m_strings.text("common.rename")) + R"(</span><menu>)" +
						renames + R"(</menu></menuitem><menuitem submenu="remove"><span>)" +
						Rml::StringUtilities::EncodeRml(m_strings.text("common.remove")) + R"(</span><menu>)" +
						removes + "</menu></menuitem>";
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
		// A parameter's name and another track's name are the engine's and the user's: data, not text to translate.
		const auto item = [](const std::string& name, const Json& target)
		{
			return R"(<menuitem qc-target=")" + Rml::StringUtilities::EncodeRml(target.dump()) +
				R"(" data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(name) + "</menuitem>";
		};
		std::string rml = R"(<menuitem class="qc-no-parameter" qc-target="">)" +
			Rml::StringUtilities::EncodeRml(m_strings.text("quickControls.noParameter")) + "</menuitem>";
		for (const Json& parameter : m_quickParameters)
			rml += item(parameter.at("name").get<std::string>(), parameter.at("target"));
		rml += R"(<menuitem submenu="mixer"><span>)" + Rml::StringUtilities::EncodeRml(m_strings.text("mixer.title")) +
			R"(</span><menu>)";
		std::vector<std::pair<uint64_t, uint64_t>> others; // track, channel
		for (const Json& track : *tracks)
			if (const auto id = track.at("id").get<uint64_t>(), channel = track.value("channel", uint64_t{0});
				id != m_track && channel != 0)
			{
				others.emplace_back(id, channel);
				rml += R"(<menuitem submenu="track" qc-track=")" + std::to_string(id) + R"(" data-i18n-user="">)" +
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
		{
			const std::string title = m_strings.text("preset.renameDialogTitle");
			dialog->SetTitle(title);
			if (Rml::Element* bar = dialog->QuerySelector(".dialog-titlebar"))
				bar->SetInnerRML(Rml::StringUtilities::EncodeRml(title));
			const auto setHelp = [this, dialog](const char* id, const char* key)
			{
				if (Rml::Element* element = dialog->GetElementById(id))
					element->SetAttribute("help", m_strings.text(key));
			};
			dialog->SetAttribute("help", m_strings.text("help.dialog.renamePreset"));
			setHelp("quick-control-preset-name", "help.dialog.renamePreset.name");
			setHelp("quick-control-preset-cancel", "help.dialog.renamePreset.cancel");
			setHelp("quick-control-preset-ok", "help.dialog.renamePreset.ok");
		}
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

	void Inspector::openFollowDialog(const std::string& mode)
	{
		if (m_followDialog || !m_root || m_root->GetContext() == nullptr)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("follow-chord-track.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The inspector can't open the dialog {}", path);
			return;
		}
		// Analyze Chords is only for MIDI notes (p. 1341).
		Rml::Element* analyze = dialog->GetElementById("follow-chord-analyze-row");
		if (analyze != nullptr && !m_noteTrack)
			analyze->GetParentNode()->RemoveChild(analyze);
		m_followTrack = m_track;
		m_followMode = mode;
		m_followDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void Inspector::closedFollowDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_followDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_followDialog.reset();
		m_stale = true; // the list shows the track's mode again, until the engine has the one chosen
		if (event.GetParameter<Rml::String>("result", "") != "ok")
			return;
		Json parameters = {{"track", m_followTrack}, {"mode", m_followMode}, {"sync", "direct"}};
		for (const char* sync : {"analyze", "known"})
			if (const Rml::Element* choice = dialog->GetElementById(std::string("follow-chord-") + sync);
				choice != nullptr && choice->HasAttribute("checked"))
				parameters["sync"] = sync;
		if (parameters.at("sync") == "known")
		{
			engine::midi::ChordSymbol chord;
			if (const auto* root =
					dynamic_cast<const Rml::ElementFormControl*>(dialog->GetElementById("follow-chord-root")))
				chord.root = static_cast<int>(std::strtol(root->GetValue().c_str(), nullptr, 10));
			if (const auto* type =
					dynamic_cast<const Rml::ElementFormControl*>(dialog->GetElementById("follow-chord-type")))
				chord.type = type->GetValue();
			parameters["chord"] = engine::midi::chordName(chord);
		}
		m_binding.send("chord.follow", std::move(parameters), whenRefused());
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
		Json steps = quickControlStep(current,
			control.GetTagName() == "select" ? Json(event.GetParameter<Rml::String>("value", ""))
											 : Json(event.GetParameter<float>("value", 0.0F)));
		if (steps.empty())
			return;
		// A drag, wheel turns or a held arrow key on the value: one undo step.
		const int gesture = event.GetParameter<int>("gesture", 0);
		sendFieldStep(gesture, stepKey(m_stepOwner, m_channel.at("id"), name), event.GetParameter<float>("value", 0.0F),
			m_strings.text("undo.changeQuickControl"), std::move(steps));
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
				{{"description", m_strings.text(write ? "undo.writeAutomation" : "undo.readAutomation")},
					{"commands", std::move(commands)}},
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
				{{"0", m_strings.text("inspector.aboveSlot", {{"number", "1"}})},
					{"1", m_strings.text("inspector.belowSlot", {{"number", "1"}})},
					{"2", m_strings.text("inspector.belowSlot", {{"number", "2"}})},
					{"3", m_strings.text("inspector.belowSlot", {{"number", "3"}})},
					{"4", m_strings.text("inspector.belowSlot", {{"number", "4"}})}},
				std::to_string(divider));
		if (!sends && m_dividerTo < 0)
			showDivider(divider);
		// The active effects (reference manual p. 574), and in a slot that has a deactivated one that one too. The
		// slot's effect is always among them, by its id while its name isn't known, as in a new inspector before
		// midiEffect.list answers: a select without its value takes the first option in its next update and sends that
		// as the user's choice, which would remove the effect from the slot.
		const auto effectsFor = [this](const std::string& loaded)
		{
			Options effects = {{"", m_strings.text("inserts.noEffect")}};
			bool known = loaded.empty();
			for (const Json& effect : m_midiEffects)
				if (effect.at("active") == true || effect.at("id") == loaded)
				{
					effects.emplace_back(effect.at("id").get<std::string>(), effect.at("name").get<std::string>());
					known = known || effect.at("id") == loaded;
				}
			if (!known)
				effects.emplace_back(loaded, loaded);
			return effects;
		};
		// A send plays to the track's own output or to another instrument track (p. 1106).
		Options outputs = {{"0", m_strings.text("inspector.trackOutput")}};
		for (const Json& track : m_project->at("tracks"))
			if (takesNotes(*m_project, track) && track.at("channel") != m_channel.at("id"))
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
			{
				widgets::fill(*select, effectsFor(id), id);
				widgets::markUserOptions(select, [](const std::string& option) { return !option.empty(); });
			}
			if (Rml::Element* on = box->QuerySelector("button[control=" + name + "-on]"))
				checked(*on, slot.at("on").get<bool>());
			if (Rml::Element* output = box->QuerySelector("select[control=" + name + "-output]"))
			{
				const Json value = slot.value("output", Json(0));
				Options choices = outputs;
				addOutputPorts(choices, value.is_string() ? value.get<std::string>() : std::string());
				widgets::fill(*output, choices, value.is_string() ? value.get<std::string>() : value.dump());
				widgets::markUserOptions(output, [](const std::string& option) { return option != "0"; });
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
				panel->SetInnerRML(info != m_midiEffects.end() ? midiEffectPanelRml(name, *info) +
							(id == "chordGenerator" ? effectKeysRml(name, m_strings) : std::string())
															   : std::string());
				panel->SetAttribute("effect", id);
				Rml::ElementList controls;
				panel->QuerySelectorAll(controls, "[control]");
				for (Rml::Element* control : controls)
					control->SetAttribute("contextmenu", "inspector-insert-menu");
			}
			if (info == m_midiEffects.end())
				continue;
			if (const Rml::Element* keys = panel->QuerySelector(".midi-effect-keys"))
			{
				std::map<int, std::string> chords;
				for (const Json& chord : slot.value("chords", Json::array()))
					chords[chord.at("key").get<int>()] = chord.at("chord").get<std::string>();
				for (int i = 0; i < keys->GetNumChildren(); ++i)
				{
					Rml::Element& key = *keys->GetChild(i);
					const auto chord = chords.find(g_effectKeysLow + i);
					const std::string note = engine::midi::pitchName(g_effectKeysLow + i);
					setClass(key, "played", chord != chords.end());
					setAttribute(key, "title",
						chord == chords.end()
							? m_strings.text("inspector.keyWithoutChord", {{"key", note}})
							: m_strings.text("inspector.keyChord", {{"key", note}, {"chord", chord->second}}));
				}
				if (Rml::Element* clear = panel->QuerySelector(".midi-effect-clear"))
					setClass(*clear, "unavailable", chords.empty());
			}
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

	// Chord events dropped on the control panel of a chord generator (p. 1336): the first onto the key under the mouse,
	// the others onto the keys after it; with Alt in place of the chords there.
	void Inspector::dropOnEffect(Rml::Event& event)
	{
		Rml::Element* slot = event.GetTargetElement()->Closest(".midi-effect-slot");
		const Rml::Element* clear = slot != nullptr ? slot->QuerySelector(".midi-effect-clear") : nullptr;
		if (clear == nullptr || !m_channel.contains("track"))
			return;
		event.StopPropagation();
		const std::vector<std::string> path = midiEffectPath(clear->GetAttribute<Rml::String>("section-slot", ""));
		m_binding.send("chord.toEffect",
			{{"track", m_channel.at("track")}, {"sends", path[0] == "midiSends"},
				{"slot", std::strtol(path[1].c_str(), nullptr, 10)},
				{"key", event.GetTargetElement()->GetAttribute<int>("pitch", g_effectKeyDefault)},
				{"events", droppedEvents(event)}, {"remap", event.GetParameter<int>("alt_key", 0) != 0}});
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
			else if (field == "chords") // Remove Chords
			{
				changed["chords"] = Json::array();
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
					m_strings.text("undo.changeMidiEffect"), Json::array({step}));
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

	void Inspector::requestMidiEffects()
	{
		m_binding.send("midiEffect.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_midiEffects = result.value.at("effects");
				m_stale = true;
			});
	}

	void Inspector::setModulatorActions(ModulatorActions actions)
	{
		if (m_insertRack)
			m_insertRack->setModulatorActions(std::move(actions));
	}

	void Inspector::setRemoteControlEditor(std::function<void(uint64_t slot)> open)
	{
		m_openRemoteControlEditor = std::move(open);
		if (m_insertRack)
			m_insertRack->setOpenRemoteControlEditor(m_openRemoteControlEditor);
	}

	bool Inspector::hasAudio() const
	{
		return m_channel.is_object() && m_channel.value("format", "none") != "none";
	}

	void Inspector::showModulatorMenu(const Rml::Element& pressed)
	{
		const Rml::Element* owner = pressed.HasAttribute("contextmenu") ? &pressed : pressed.Closest("[contextmenu]");
		const auto id = owner == nullptr ? Rml::String() : owner->GetAttribute<Rml::String>("contextmenu", "");
		ModulatorMenu* menu = id == "inspector-send-menu" ? m_sendModulatorMenu.get() : nullptr;
		if (id == "inspector-parameter-menu")
			menu = m_modulatorMenu.get();
		if (menu == nullptr)
			return;
		const Json* track = findIn(m_project, "tracks", m_track);
		const bool audio = track != nullptr && hasAudio();
		menu->show(audio ? m_track : 0, audio ? track->at("name").get<std::string>() : std::string(),
			modulationTarget(modulatedParam(*owner)));
	}

	void Inspector::setMidiParameterMenu(const Rml::Element& target)
	{
		const Rml::Element* control = target.HasAttribute("control") ? &target : target.Closest("[control]");
		const std::vector<std::string> path = control != nullptr
			? midiEffectPath(control->GetAttribute<Rml::String>("control", ""))
			: std::vector<std::string>();
		Json parameter;
		std::string name;
		const bool sends = !path.empty() && path[0] == "midiSends";
		if (path.size() == 4 && (sends || path[0] == "midiInserts") && path[2] == "parameter")
		{
			const auto index = std::strtoul(path[1].c_str(), nullptr, 10);
			const Json slots = m_channel.is_object() ? m_channel.at(path[0]).at("slots") : Json::array();
			const std::string effect = index < slots.size() ? slots.at(index).value("effect", std::string()) : "";
			for (const Json& info : m_midiEffects)
				if (info.at("id") == effect)
					for (const Json& each : info.at("parameters"))
						if (each.at("key") == path[3])
						{
							name = each.at("name").get<std::string>();
							parameter = {{"type", "midiEffect"},
								{"number", index + (sends ? engine::midi::g_effectSlots : 0)},
								{"parameter", each.at("id")}};
						}
		}
		if (m_insertRack)
			m_insertRack->setParameterMenu(m_track, parameter, name);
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

		// Whether an element is the Surround Pan section's converter name or within it: Closest starts at the parent,
		// so a click on the name itself needs Matches (reference manual pp. 831-835).
		bool atConverterName(Rml::Element& element)
		{
			const char* const selector = ".inspector-panner-converter";
			return element.Matches(selector) || element.Closest(selector) != nullptr;
		}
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
		if (event.GetType() == g_chordDrop)
		{
			dropOnEffect(event);
			return;
		}
		if (m_quickPresetDialog && event.GetCurrentElement() == m_quickPresetDialog.get())
		{
			closedQuickPresetDialog(event);
			return;
		}
		if (m_followDialog && event.GetCurrentElement() == m_followDialog.get())
		{
			closedFollowDialog(event);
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
			// A right click on the Surround Pan section's miniature or the converter's name checks the Channel Panner
			// submenu's entry the channel plays, before the menu shows (pp. 831-833).
			if (event.GetParameter<int>("button", 0) == 1 && m_channel.is_object() &&
				(pannerViewAt(*target) != nullptr || atConverterName(*target)))
				checkPannerMenu();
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
					if (m_sendNumber >= 1 && m_sendNumber <= g_sends)
					{
						const bool pre = m_channel.at("sends").at(m_sendNumber - 1).at("preFader").get<bool>();
						m_sendPre = fieldValue(stepKey(m_stepOwner, m_sendChannel,
												   "send-" + std::to_string(m_sendNumber) + "-preFader"),
										pre ? "1" : "0") != "1";
						if (Rml::Element* item = m_sendMenu->QuerySelector(".send-pre"))
							widgets::showText(
								*item, m_strings.text(m_sendPre ? "mixer.moveToPreFader" : "mixer.moveToPostFader"));
						if (Rml::Element* item = m_sendMenu->QuerySelector(".send-add-effect"))
						{
							if (m_addEffectTrack)
								item->RemoveAttribute("disabled");
							else
								item->SetAttribute("disabled", "");
						}
					}
				}
				showModulatorMenu(*target);
				const Rml::Element* row = stepRow(*target);
				m_touchedStep = row != nullptr ? row->GetAttribute<int>("step", -1) : -1;
				if (Rml::Element* menu = m_stepMenu.get())
					for (const auto& [item, off] : {std::pair{".arranger-remove-touched", m_touchedStep < 0},
							 std::pair{".arranger-remove-selected", m_selectedSteps.empty()}})
						if (Rml::Element* found = menu->QuerySelector(item))
						{
							if (off)
								found->SetAttribute("disabled", "");
							else
								found->RemoveAttribute("disabled");
						}
				// A right click on a MIDI effect's panel: the shared insert menu adds its parameter to the quick
				// controls (p. 1009). The insert slots' menu is the InsertRack's.
				const Rml::Element* box = target->IsClassSet("insert") ? target : target->Closest(".insert");
				if (box == nullptr && target->Closest(".midi-effect-panel") != nullptr)
					setMidiParameterMenu(*target);
			}
			break;
		case Rml::EventId::Click:
			// The Channel Panner submenu's choice (pp. 831-833): the panner the routing gives, or the converter. The
			// click may be on the item's text.
			if (const Rml::Element* item =
					target->HasAttribute("channel-panner") ? target : target->Closest("[channel-panner]");
				item != nullptr && m_channel.is_object() && !item->HasAttribute("disabled"))
			{
				const std::string choice = item->GetAttribute<Rml::String>("channel-panner", "");
				if (choice != m_channel.value("channelPanner", std::string("panner")))
					m_binding.send(
						"channel.set", {{"channel", m_channel.at("id")}, {"channelPanner", choice}}, whenRefused());
			}
			if (m_sendMenu && target->Closest("menu") == m_sendMenu.get() && !target->HasAttribute("disabled"))
			{
				const Json* channel = findIn(m_project, "channels", m_sendChannel);
				if (channel != nullptr && m_sendNumber >= 1 && m_sendNumber <= g_sends)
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
			// R and W; the click may be on the button's icon.
			if (const char* selector = "button[control=read], button[control=write]"; m_channel.is_object())
				if (const Rml::Element* button = target->Matches(selector) ? target : target->Closest(selector);
					button != nullptr && !button->HasAttribute("disabled"))
					switchAutomation(*button);
			if (target->IsClassSet("inspector-edit-instrument") && !target->HasAttribute("disabled") &&
				m_editInstrument && m_channel.is_object())
				m_editInstrument(m_channel.at("id").get<uint64_t>());
			if (target->IsClassSet("inspector-edit") && m_editChannel && m_track != 0)
				m_editChannel(m_track); // Edit Channel Settings (reference manual p. 500)
			// A speaker button in the panner miniature (p. 829): solo, mute or disable that speaker.
			if (target->HasAttribute("speaker") && target->IsClassSet("panner-speaker") && m_channel.is_object())
				clickSpeaker(*target, event);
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
			if (target->IsClassSet("inspector-layers-create"))
				createLayered();
			if (const Json* layered = layeredOf(m_project, m_track))
			{
				if (target->IsClassSet("inspector-layer-add"))
					m_binding.send(
						"layered.addLayer", {{"folder", layered->at("folder")}, {"instrument", ""}}, whenRefused());
				if (target->IsClassSet("inspector-layer-channel"))
					if (const Rml::Element* of = target->Closest(".inspector-layer"))
						toggleLayerChannel(
							of->GetAttribute<uint64_t>("layer", 0), target->GetAttribute<int>("channel", 0));
				const Rml::Element* block =
					target->IsClassSet("inspector-layer-remove") ? target->Closest(".inspector-layer") : nullptr;
				if (block != nullptr)
					m_binding.send("layered.removeLayer",
						{{"folder", layered->at("folder")}, {"track", block->GetAttribute<uint64_t>("layer", 0)}},
						whenRefused());
			}
			// Show Additional Functions (p. 1302, #2120) opens its pop-up menu: Show only used Expressions shows only
			// the rows of the expressions the track's notes have points of, the others set the visibility.
			if (target->IsClassSet("inspector-expression-functions") && m_expressionMenu)
				openMenu(*m_expressionMenu.get(),
					{target->GetAbsoluteLeft(), target->GetAbsoluteTop() + target->GetOffsetHeight()});
			if (m_track != 0 && target->IsClassSet("inspector-latch-reset")) // p. 1308
				m_binding.send("noteExpression.resetLatchBuffer", {{"track", m_track}}, whenRefused());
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
			if (const auto slot = target->GetAttribute<Rml::String>("section-slot", ""); !slot.empty())
				changeMidiEffect(slot + "-chords", event);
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
			// A double click on the panner miniature opens the panner's window (p. 815), not on a speaker button:
			// two clicks there solo, mute or disable the speaker instead (p. 829).
			if (pannerViewAt(*target) != nullptr && !target->HasAttribute("speaker"))
				if (m_channel.is_object() && m_openPanner)
					m_openPanner(m_channel.at("id").get<uint64_t>());
			// A double click on the converter's name in the panner's place opens its panel (pp. 833-835).
			if (atConverterName(*target) && m_channel.is_object() && m_openConverter &&
				pannerOf(*m_project, m_channel) == engine::Panner::Converter)
				m_openConverter(m_channel.at("id").get<uint64_t>());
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
			if (target->GetTagName() == "panner")
			{
				changePanner(event);
			}
			else if (!m_showing && !m_dropping && (target->HasAttribute("control") || target->HasAttribute("param")))
			{
				change(*target, event);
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
			parameters["addEvents"] = droppedEvents(event);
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
		if (!control.HasAttribute("control") && control.HasAttribute("param"))
		{
			changeChannelStrip(control, event);
			return;
		}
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
		if (name.rfind("layer-", 0) == 0)
		{
			changeLayer(name, event);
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
		if (name == "lock")
		{
			const bool lock = event.GetParameter<bool>("value", false);
			const Json* track = findIn(m_project, "tracks", m_track);
			if (track != nullptr && track->value("lock", false) != lock)
				m_binding.send("track.set", {{"track", m_track}, {"lock", lock}}, whenRefused());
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
		if (name == "extension")
		{
			m_stale = true; // shows what the track has until the project says otherwise
			if (m_chooseExtension && m_track != 0)
				m_chooseExtension(m_track, event.GetParameter<Rml::String>("value", ""));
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
			// The first time a mode is chosen, the Follow Chord Track dialog asks what the notes were played over.
			if (name == "followChords" && value != "off" && !m_followSynced)
			{
				openFollowDialog(value);
				return;
			}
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
		if (name == "followStartVoicing")
		{
			m_binding.send("chord.follow",
				{{"track", m_track},
					{"startVoicing", static_cast<int>(std::lround(event.GetParameter<float>("value", 0.0F)))}},
				whenRefused());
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
			return; // the shared insert rack handles its own controls
		}
		if (name == "noteExpression-bypass" || name == "noteExpression-recordMidi" ||
			name == "noteExpression-overdub" || name == "noteExpression-latchBuffer")
		{
			m_binding.send("noteExpression.set",
				{{"track", m_track},
					{name.substr(std::string("noteExpression-").size()), event.GetParameter<bool>("value", false)}},
				whenRefused());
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
		if (name == "volume" || name == "pan" || name == "delay" || name == "midiVolume" || name == "midiPan")
		{
			// A drag, wheel turns or a held arrow key: one undo step.
			const double number = event.GetParameter<float>("value", 0.0F);
			const Json channel = m_channel.at("id");
			Json value = number;
			if (name == "pan")
				value = number / 100.0;
			else if (name != "volume" && name != "delay")
				value = std::lround(number); // a MIDI value
			const Json step = {
				{"command", "channel.set"}, {"parameters", {{"channel", channel}, {name, std::move(value)}}}};
			const char* undoId = "undo.changeDelay";
			if (name != "delay")
				undoId = name == "volume" || name == "midiVolume" ? "undo.changeVolume" : "undo.changePan";
			sendFieldStep(event.GetParameter<int>("gesture", 0), stepKey(m_stepOwner, channel, name),
				static_cast<float>(number), m_strings.text(undoId), Json::array({step}));
			return;
		}
		std::string key = name;
		Json value;
		if (name == "mute" || name == "monitor" || name == "record" || name == "latencyCompensation")
		{
			if (control.HasAttribute("disabled"))
			{
				m_stale = true; // shows the channel's state again
				return;
			}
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
		else if (name == "input")
		{
			if (inputChoice(m_channel) != picked)
				sendChannelChoice(inputRoute(picked));
			return;
		}
		else if (name == "output")
		{
			if (outputChoice(m_channel) != picked)
				sendChannelChoice(outputRoute(picked));
			return;
		}
		else if (name == "device" || name == "instrument")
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
		else if (name == "program" && track != nullptr && track->at("type") == "instrument" &&
			!InstrumentChoices::external(m_channel))
		{
			const auto program = event.GetParameter<Rml::String>("value", "none");
			if (program == "none")
				m_stale = true; // No Program loads nothing: shows the program the instrument still has
			else if (program != m_instruments.programs(m_channel).second)
				m_binding.send(
					"instrument.loadProgram", {{"channel", m_channel.at("id")}, {"program", program}}, whenRefused());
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
		if (key == "applyTuning" || key == "useForAnalysis")
		{
			sendChannel({{"modifiers", {{key, event.GetParameter<bool>("value", false)}}}});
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
			m_strings.text("undo.changeMidiModifiers"), Json::array({step}));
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
		sendControlStep(0, key, Json::array({shown}),
			m_strings.text(name == "midiInput" ? "undo.changeMidiInput" : "undo.changeChannel"), std::move(commands));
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
