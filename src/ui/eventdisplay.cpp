// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/eventdisplay.h"

#include "engine/document/folderparts.h"
#include "engine/midi/drumscore.h"
#include "engine/midi/patterns.h"
#include "platform/log.h"
#include "ui/cursors.h"
#include "ui/livereload.h"
#include "ui/rmlui.h"
#include "ui/stringtable.h"
#include "ui/wheel.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// Zoom limits, in seconds per dp: about half a sample at 48 kHz, and an hour in a minute of dp.
		constexpr double g_minScale = 1e-5;
		constexpr double g_maxScale = 60.0;
		constexpr double g_cutDistance = 4.0;      // dp between the cutting positions for them to show
		constexpr double g_hitpointDistance = 4.0; // dp between hitpoints for them to show in the project window
		constexpr double g_minTrackZoom = 0.25;
		constexpr double g_maxTrackZoom = 8.0;
		constexpr double g_zoomStep = 2.0;            // zoom in and out
		constexpr double g_minGridLineDistance = 4.0; // dp between grid lines, or none show
		constexpr size_t g_maxGridLines = 4096;
		// The canvases of the grid lines on metronome clicks, by accent (reference manual p. 320).
		constexpr std::array<const char*, 4> g_accentGridClasses = {
			"grid-accents accent-1", "grid-accents accent-2", "grid-accents accent-3", "grid-accents accent-4"};
		constexpr float g_gridLinesHeight = 100000.0F; // dp: one lane down the whole area
		constexpr double g_verticalZoomStep = 1.25;    // track heights
		constexpr double g_wheelZoomStep = 1.25;       // per line of the mouse wheel
		constexpr double g_wheelScroll = 0.1;          // of the view's width per line, scrolling across
		constexpr double g_dragZoomDistance = 40.0;    // dp dragged in the ruler to zoom by a factor of 2
		constexpr double g_overviewEdge = 4.0;         // dp either side of the overview rectangle's edges
		constexpr double g_locatorDragStart = 3.0;     // dp a press on the locator range moves to be a drag
		constexpr double g_selectionMargin = 0.02;     // of the view, beside a selection zoomed to

		// The event display's preferences (reference manual pp. 1603-1604, 1607; #1313).
		constexpr std::array<const char*, 13> g_displayKeys = {"ui.showEventNames", "ui.hideTruncatedEventNames",
			"ui.highlightSelectedEventBorders", "ui.eventOpacity", "ui.smallestTrackHeightForData",
			"ui.smallestTrackHeightForName", "ui.appendClipName", "ui.waveformBrightness", "ui.partDataMode",
			"ui.showControllers", "ui.noteBrightness", "ui.controllerBrightness", "editing.useDrumEditor"};

		// What the display listens to in its root element and in its document.
		constexpr std::array<Rml::EventId, 8> g_rootEvents = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Mouseover, Rml::EventId::Mouseout, Rml::EventId::Mousescroll, Rml::EventId::Dblclick,
			Rml::EventId::Dragdrop, Rml::EventId::Dragend};
		constexpr std::array<Rml::EventId, 7> g_documentEvents = {Rml::EventId::Mousemove, Rml::EventId::Mouseup,
			Rml::EventId::Resize, Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown,
			Rml::EventId::Keyup};
		// What the display listens to in a floating toolbar's window (#1322): its controls' clicks and changes.
		constexpr std::array<Rml::EventId, 2> g_toolbarEvents = {Rml::EventId::Click, Rml::EventId::Change};

		Rml::Element& add(Rml::Element& parent, const char* tag, const char* classes)
		{
			Rml::ElementPtr element = parent.GetOwnerDocument()->CreateElement(tag);
			element->SetClassNames(classes);
			return *parent.AppendChild(std::move(element));
		}

		template <typename T> T& addCanvas(Rml::Element& parent, const char* tag, const char* classes)
		{
			auto* canvas = dynamic_cast<T*>(&add(parent, tag, classes));
			if (canvas == nullptr)
				throw std::logic_error(std::string("<") + tag + "> isn't registered (ui::registerCanvas)");
			return *canvas;
		}

		// A press in an in-place editor (#131, ui/inplaceeditor.h) is the editor's, not the lanes' under it.
		bool inInPlaceEditor(const Rml::Element* element)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->IsClassSet("in-place-editor"))
					return true;
			return false;
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		// A name's place in the engine's list of a score setting's choices, the first for one it doesn't have.
		template <size_t Size> size_t choiceIndex(const std::array<const char*, Size>& names, const Json& name)
		{
			for (size_t i = 0; i < names.size(); ++i)
				if (name == names.at(i))
					return i;
			return 0;
		}

		// How notation shows a drum map's sounds, by pitch (reference manual p. 1237, #1838).
		std::shared_ptr<const std::vector<PartContents::DrumNotation>> drumNotation(const Json& sounds)
		{
			using Mark = PartContents::TechniqueMark;
			std::vector<PartContents::DrumNotation> notation(engine::g_drumSounds);
			for (const Json& sound : sounds)
			{
				PartContents::DrumNotation& shown = notation.at(sound.at("pitch").get<size_t>());
				shown.shown = sound.at("instrumentType") != "none";
				shown.displayNote = sound.at("displayNote").get<int>();
				shown.notehead = static_cast<PartContents::Notehead>(
					choiceIndex(engine::midi::g_drumNoteheads, sound.at("notehead")));
				shown.voice = choiceIndex(engine::midi::g_drumVoices, sound.at("voice"));
				const auto technique = sound.at("technique").get<std::string>();
				if (technique == "open")
					shown.mark = Mark::Open;
				else if (technique == "halfOpen")
					shown.mark = Mark::HalfOpen;
				else if (technique == "closed" || technique == "mute")
					shown.mark = Mark::Closed;
			}
			return std::make_shared<const std::vector<PartContents::DrumNotation>>(std::move(notation));
		}
	}

	EventDisplay::EventDisplay(engine::Engine& engine, EngineBinding& binding, ProjectReads& reads,
		const StringTable& strings, Rml::Element& root)
		: m_engine(engine), m_binding(binding), m_reads(reads), m_strings(strings),
		  m_wheelSteps(binding.stepOwner("event display") + "wheel"),
		  m_curveSteps(binding.stepOwner("event display") + "curve"), m_root(root.GetObserverPtr()),
		  m_document(root.GetOwnerDocument()), m_reloadEvent(g_documentReloadEvent),
		  m_autoScroll(binding, g_autoScrollKey,
			  [this]
			  {
				  follow();
				  showAutoScroll();
			  })
	{
		m_overview = &add(root, "div", "overview");
		m_overviewEvents = &addCanvas<EventLanes>(*m_overview, "event-lanes", "overview-events");
		m_overviewView = &add(*m_overview, "div", "overview-view");
		Rml::Element& timeline = add(root, "div", "timeline");
		m_ruler = &addCanvas<Ruler>(timeline, "ruler", "timeline-ruler");
		m_locatorRange = &add(*m_ruler, "div", "locator-range");
		m_locatorHandles = {&add(*m_ruler, "div", "locator-handle left-locator"),
			&add(*m_ruler, "div", "locator-handle right-locator")};
		m_area = &add(timeline, "div", "event-area");
		m_locatorArea = &add(*m_area, "div", "locator-area");
		m_gridLines = &addCanvas<EventLanes>(*m_area, "event-lanes", "grid-lines");
		for (size_t i = 0; i < m_accentLines.size(); ++i)
			m_accentLines.at(i) = &addCanvas<EventLanes>(*m_area, "event-lanes", g_accentGridClasses.at(i));
		m_folderLanes = &addCanvas<EventLanes>(*m_area, "event-lanes", "folder-data");
		m_lanes = &addCanvas<EventLanes>(*m_area, "event-lanes", "events");
		m_mutedLanes = &addCanvas<EventLanes>(*m_area, "event-lanes", "muted-events");
		m_selectedLanes = &addCanvas<EventLanes>(*m_area, "event-lanes", "selected-events");
		m_waveforms = std::make_unique<EventWaveforms>(binding, add(*m_area, "div", "waveforms"));
		m_snapPoints = &addCanvas<EventLanes>(*m_area, "event-lanes", "snap-points");
		m_contents = &addCanvas<PartContents>(*m_area, "part-contents", "part-contents");
		m_mutedContents = &addCanvas<PartContents>(*m_area, "part-contents", "muted-events");
		m_names = &addCanvas<EventNames>(*m_area, "event-names", "event-names");
		m_mutedNames = &addCanvas<EventNames>(*m_area, "event-names", "muted-events");
		m_fadeLines = &addCanvas<FadeLines>(*m_area, "fade-lines", "fades");
		m_partMarks = &add(*m_area, "div", "part-marks");
		m_cuts = &add(*m_area, "div", "cutting-positions");
		m_hitpoints = &add(*m_area, "div", "hitpoints");
		m_volumeReadout = &add(*m_area, "div", "volume-readout tooltip");
		m_dragInfo = &add(*m_area, "div", "drag-info tooltip");
		for (const char* row : {"start", "end", "length"})
			add(*m_dragInfo, "div", row);
		m_automationArea = &add(*m_area, "div", "automation-lanes");
		m_editor = &add(*m_area, "div", "automation-editor");
		m_scaleHandle = &add(*m_area, "div", "automation-scale");
		m_curveEditor = &add(*m_area, "div", "volume-curve-editor");
		m_rangeElement = &add(*m_area, "div", "range-selection");
		m_rangeVolume = &add(*m_rangeElement, "div", "range-volume");
		m_rectangle = &add(*m_area, "div", "tool-rectangle");
		m_crossVertical = &add(*m_area, "div", "cross-hair-vertical");
		m_crossHorizontal = &add(*m_area, "div", "cross-hair-horizontal");
		m_cursorLine = &add(timeline, "div", "project-cursor");
		m_stepCursor = &add(timeline, "div", "step-input-cursor");
		m_stepCursor->SetClass("hidden", true);
		add(*m_stepCursor, "div", "step-input-handle");
		m_punchHandles = {&add(timeline, "div", "punch-handle punch-in hidden"),
			&add(timeline, "div", "punch-handle punch-out hidden")};
		for (const Rml::EventId id : g_rootEvents)
			root.AddEventListener(id, this);
		// On the document, for files dropped on the track list too.
		m_document->AddEventListener(g_fileDropEvent, this);
		for (const Rml::EventId id : g_documentEvents)
			m_document->AddEventListener(id, this);
		m_document->AddEventListener(m_reloadEvent, this); // the document is loaded again, its elements freed
		findControls();
		showRuler();

		m_actions = {{"zoom.in", [this] { zoomIn(); }}, {"zoom.out", [this] { zoomOut(); }},
			{"zoom.inVertically", [this] { zoomInVertically(); }},
			{"zoom.outVertically", [this] { zoomOutVertically(); }}, {"zoom.full", [this] { zoomFull(); }},
			{"zoom.toSelection", [this] { zoomToSelection(true); }},
			{"zoom.toSelectionHorizontally", [this] { zoomToSelection(false); }}, {"zoom.undo", [this] { undoZoom(); }},
			{"zoom.redo", [this] { redoZoom(); }}, {"view.autoScroll", [this] { setAutoScroll(!m_autoScroll.on()); }}};
		addEditActions();
		addFadeActions();
		addVolumeActions();
		addToolActions();
		addTimeWarpActions();
		addAutomationActions();
		// While Snap to Zero Crossing is still moving the range's edges, actions wait, so that an edit right after a
		// range is drawn, such as Delete, edits the range where its edges go; engine key commands wait with them.
		for (auto& [name, action] : m_actions)
			action = [this, run = std::move(action)]
			{
				// The binding holds it, which may outlive the display.
				m_binding.afterAwaited(
					[run, alive = std::weak_ptr<bool>(m_alive)]
					{
						if (!alive.expired())
							run();
					});
			};
		setToolModifiers(Json::object());

		// A step that changed only channels or a bus's volume, such as each step of a fader drag, needs no read
		// (#1881): the display takes their channel.changed into its project, for the views that show it (the track
		// list, the inspector), and their bus.volume.changed likewise, and shows the toolbar's state buttons again
		// and asks again for the automation targets whose static values the channels or busses may have changed.
		for (const char* event : {"history.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event,
				[this](const engine::Event& changed)
				{
					const std::vector<engine::Event> steps = m_channelSteps.settle(
						changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"});
					// Before its first read is in, the display has no project to take the channels into: it reads it.
					if (m_project.is_object() &&
						changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					{
						bool channels = false;
						for (const engine::Event& step : steps)
						{
							if (step.data.contains("channel"))
							{
								takeChannel(step);
								channels = true;
							}
							else
							{
								takeBus(m_project, step); // a bus's fader; the project shows busses too
							}
						}
						if (channels)
							showStates(m_project); // the toolbar's mute, solo and listen buttons
						requestChangedTargets();
						return;
					}
					requestProject();
					requestMarkers();
				}));
		m_subscriptions.push_back(
			m_binding.on("channel.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("bus.volume.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("bus.sections.changed", [this](const engine::Event& event) { m_channelSteps.keep(event); }));
		m_subscriptions.push_back(
			m_binding.on("job.finished", [this](const engine::Event& event) { importJobEnded(event.data.at("job")); }));
		m_subscriptions.push_back(m_binding.on("recording.changed",
			[this](const engine::Event& event)
			{
				m_recordingFresh = true;
				m_recording = event.data;
				showProject();
			}));
		const auto recordingEnded = [this](const engine::Event&)
		{
			m_recordingFresh = true;
			m_recording = engine::Json{{"tracks", engine::Json::array()}};
			m_recordingEventIds.clear();
			m_nextRecordingEventId = uint64_t{1} << 62;
			showProject();
		};
		m_subscriptions.push_back(m_binding.on("recording.added", recordingEnded));
		m_subscriptions.push_back(m_binding.on("recording.failed", recordingEnded));
		// A dialog for the old project's events or parts closes: OK would act on whatever has those ids in the new
		// project (#1586).
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				m_copied = false; // a new or opened project empties the range clipboard
				// Nothing of the old project stays selected: Delete would remove what has those ids in the new one
				// (#2960).
				select({});
				m_automationRange.reset();
				setRange(std::nullopt);
				if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_dialog.get());
					dialog != nullptr && m_dialogForObjects)
					closeDialog(*dialog, "cancel");
				// The old project's open automation tracks and selected points go too: the new one's get their ids
				// again.
				m_openAutomation.clear();
				m_shownGroup.clear(); // the Show options start with a group's first set again
				m_automationHeights.clear();
				m_selectedPoints.clear();
				m_pointsBefore.clear();
				m_automationRangeBefore.reset();
				m_targets.clear();
				m_targetsKeys.clear();
				m_importJobs.clear(); // an import of the old project has nothing to say any more
				m_recording = engine::Json{{"tracks", engine::Json::array()}};
				m_recordingEventIds.clear();
				m_nextRecordingEventId = uint64_t{1} << 62;
			}));
		m_subscriptions.push_back(
			m_binding.on("rangeClipboard.changed", [this](const engine::Event&) { m_copied = true; }));
		// The ruler follows snap.changed; keep the cached primary format without another project.get, and the nudge
		// settings' steps with it while the nudge grid follows it.
		m_subscriptions.push_back(m_binding.on("project.changed",
			[this](const engine::Event& event)
			{
				if (const auto format = event.data.find("timeFormat");
					format != event.data.end() && m_project.is_object())
				{
					m_project["timeFormat"] = *format;
					showNudge();
				}
			}));
		// The Visibility tab's hidden tracks (no undo step, so no project read follows): the in-place editors show
		// m_project again on every view change, and their marker lines leave out the hidden marker tracks (#2752).
		m_subscriptions.push_back(m_binding.on("trackVisibility.changed",
			[this](const engine::Event& event)
			{
				if (m_project.is_object() && event.data.contains("hidden"))
					m_project["trackVisibility"]["hidden"] = event.data.at("hidden");
			}));
		m_subscriptions.push_back(m_binding.on(
			"transport.changed", [this](const engine::Event& event) { followTransport(event.data, event.request); }));
		m_subscriptions.push_back(
			m_binding.on("chordPads.changed", [this](const engine::Event& event) { followChordPads(event.data); }));
		m_binding.send("chordPads.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followChordPads(result.value);
			});
		m_subscriptions.push_back(m_binding.on("snap.changed",
			[this](const engine::Event& event)
			{
				takeSnap(event.data);
				showSnap();
				showNudge(); // the nudge grid follows it while it is linked to the snap grid
			}));
		m_subscriptions.push_back(
			m_binding.on("nudge.changed", [this](const engine::Event& event) { takeNudge(event.data); }));
		m_subscriptions.push_back(m_binding.on("metronome.changed",
			[this](const engine::Event& event)
			{
				takeClickPatterns(event.data);
				showGrid();
			}));
		m_subscriptions.push_back(m_binding.on("quantize.changed",
			[this](const engine::Event& event)
			{
				m_quantize = engine::midi::quantizeSettingsFromJson(event.data.at("settings"));
				showGrid(); // the quantize grid's lines
			}));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto presets = values.find("ui.zoomPresets"); presets != values.end())
				{
					m_presets = *presets;
					m_presetsKnown = true;
					showPresets();
				}
				if (const auto rate = values.find(g_userFramesPerSecondKey);
					rate != values.end() && rate->is_number_integer())
					followUserFrames(rate->get<int>());
				if (const auto mode = values.find("ui.folderData"); mode != values.end())
					setFolderMode(mode->get<std::string>());
				if (const auto modifiers = values.find("ui.toolModifiers"); modifiers != values.end())
				{
					setToolModifiers(*modifiers);
					m_modifiersKnown = true;
				}
				if (const auto toolbox = values.find("ui.toolboxOnRightClick"); toolbox != values.end())
				{
					m_toolboxOnRightClick = toolbox->get<bool>();
					m_toolboxKnown = true;
					showContextMenus();
				}
				if (const auto notifies = values.find("ui.toolSwitchNotification"); notifies != values.end())
				{
					m_notifies = notifies->get<bool>();
					m_notifiesKnown = true;
				}
				if (const auto constrain = values.find("audio.constrainLatency"); constrain != values.end())
				{
					m_constrainLatency = constrain->get<bool>();
					m_constrainLatencyKnown = true;
					showConstrainLatency();
				}
				if (const auto zoom = values.find("ui.zoomToolHorizontalOnly"); zoom != values.end())
				{
					m_zoomHorizontalOnly = zoom->get<bool>();
					m_zoomHorizontalOnlyKnown = true;
				}
				if (const auto wheel = values.find("editing.wheelEventVolumeAndFades"); wheel != values.end())
				{
					m_wheelVolume = wheel->get<bool>();
					m_wheelVolumeKnown = true;
				}
				if (const auto splits = values.find("editing.rangeToolSplitsPartlySelectedEvents");
					splits != values.end())
				{
					m_rangeSplits = splits->get<bool>();
					m_rangeSplitsKnown = true;
				}
				if (const auto muted = values.find("editing.treatMutedAudioLikeDeleted"); muted != values.end())
				{
					m_treatMutedKnown = true;
					setTreatMutedAudioLikeDeleted(muted->get<bool>());
				}
				if (const auto delay = values.find("editing.dragDelay"); delay != values.end())
				{
					m_dragDelay = delay->get<double>() / 1000.0;
					m_dragDelayKnown = true;
				}
				bool display = false;
				for (const char* key : g_displayKeys)
					if (const auto value = values.find(key); value != values.end())
					{
						takeDisplayPreference(key, *value);
						m_displayKnown.insert(key);
						display = true;
					}
				if (display)
					showDisplayPreferences();
			}));
		const std::weak_ptr<bool> alive = m_alive;
		requestProject();
		m_binding.send("recording.get", Json::object(),
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_recordingFresh)
				{
					m_recording = result.value;
					showProject();
				}
			});
		m_binding.send("transport.get", Json::object(),
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followTransport(result.value, result.request);
			});
		m_binding.send("settings.get", {{"key", "ui.zoomPresets"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_presetsKnown) // newer changes win
				{
					m_presets = result.value.at("value");
					showPresets();
				}
			});
		m_binding.send("settings.get", {{"key", g_userFramesPerSecondKey}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_userFramesKnown &&
					result.value.at("value").is_number_integer())
					followUserFrames(result.value.at("value").get<int>());
			});
		// Shown once all have answered, not once each.
		m_displayAsked = g_displayKeys.size();
		for (const char* key : g_displayKeys)
			m_binding.send("settings.get", {{"key", key}},
				[this, alive, name = std::string(key)](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (result.ok() && m_displayKnown.count(name) == 0) // newer changes win
						takeDisplayPreference(name, result.value.at("value"));
					if (m_displayAsked == 0)
						return;
					--m_displayAsked;
					if (m_displayAsked == 0)
						showDisplayPreferences();
				});
		m_binding.send("settings.get", {{"key", "ui.folderData"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					setFolderMode(result.value.at("value").get<std::string>());
			});
		m_binding.send("settings.get", {{"key", "ui.toolModifiers"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_modifiersKnown) // newer changes win
					setToolModifiers(result.value.at("value"));
			});
		m_binding.send("settings.get", {{"key", "ui.toolboxOnRightClick"}},
			[this, alive](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_toolboxKnown)
					return;
				m_toolboxOnRightClick = result.value.at("value").get<bool>();
				showContextMenus();
			});
		m_binding.send("settings.get", {{"key", "ui.toolSwitchNotification"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_notifiesKnown)
					m_notifies = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "audio.constrainLatency"}},
			[this, alive](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_constrainLatencyKnown)
					return;
				m_constrainLatency = result.value.at("value").get<bool>();
				showConstrainLatency();
			});
		m_binding.send("settings.get", {{"key", "ui.zoomToolHorizontalOnly"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_zoomHorizontalOnlyKnown)
					m_zoomHorizontalOnly = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "editing.wheelEventVolumeAndFades"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_wheelVolumeKnown)
					m_wheelVolume = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_rangeSplitsKnown)
					m_rangeSplits = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_treatMutedKnown) // newer changes win
					setTreatMutedAudioLikeDeleted(result.value.at("value").get<bool>());
			});
		m_binding.send("settings.get", {{"key", "editing.dragDelay"}},
			[this, alive](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_dragDelayKnown) // newer changes win
					m_dragDelay = result.value.at("value").get<double>() / 1000.0;
			});
		requestMarkers();
		showAutoScroll();
		showTools();

		root.GetOwnerDocument()->UpdateDocument(); // lays it out, so that it knows its size
		apply();
	}

	EventDisplay::~EventDisplay()
	{
		if (m_dialog)
		{
			m_dialog->RemoveEventListener(Rml::EventId::Click, this);
			m_dialog->GetOwnerDocument()->Close();
		}
		// What the play tool auditions, or scrubs while it resizes, ends with the display, as when the project window
		// closes during the press, by a key command (#1136).
		if (m_drag == Drag::Play || m_resizeScrubs)
		{
			try
			{
				m_binding.send("audition.stop", Json::object());
			}
			catch (const std::exception&) // NOLINT(bugprone-empty-catch): nothing to do about it while it goes
			{
			}
		}
		if (!alive())
			return;
		removeListeners();
	}

	float EventDisplay::dpRatio() const
	{
		const Rml::Context* context = alive() ? m_root->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	double EventDisplay::width() const
	{
		return alive() ? m_lanes->GetClientWidth() / dpRatio() : 0.0;
	}

	double EventDisplay::height() const
	{
		return alive() ? m_lanes->GetClientHeight() / dpRatio() : 0.0;
	}

	double EventDisplay::visibleLength() const
	{
		return width() * m_view.scale;
	}

	double EventDisplay::projectLength() const
	{
		return std::max(m_end, m_length);
	}

	double EventDisplay::overviewLength() const
	{
		return std::max(projectLength(), m_view.start + visibleLength());
	}

	double EventDisplay::dpFrom(Rml::Element& element, float x) const
	{
		return (x - element.GetAbsoluteLeft()) / dpRatio();
	}

	void EventDisplay::takeChannel(const engine::Event& channelChanged)
	{
		Json before;
		const Json* after = ui::takeChannel(m_project, channelChanged, &before);
		if (after == nullptr)
			return;
		++m_loads;
		// A read that is out may come from before a step that came before this channel: the project isn't as new as
		// this channel until it is in.
		if (!m_loading)
			m_read = m_binding.handed();
		// The track lanes show nothing of a channel, the track list's controls may; the automation lanes' static values
		// come from their targets (requestChangedTargets).
		if (m_layoutListener && !levelsOnly(before, *after))
			m_layoutListener();
	}

	// Reads the whole project after every change but the channels' (#1881), through the shared reads, so that the
	// views that read it too share one project.get per change (#378, #1880); while one read is out, a newer change
	// only marks a re-read, so each answer loads the project once. Read only what the events name if large projects
	// lag.
	void EventDisplay::requestProject()
	{
		if (m_loading)
		{
			m_stale = true; // asks again when this answer is in
			return;
		}
		m_loading = true;
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				if (result.ok())
				{
					m_project = result.value;
					addBusRows(m_project);
					++m_loads;
					++m_answers;
					m_read = m_binding.handed();
					// Settings, not undo steps: only a fresh answer has them, not m_project shown again later.
					takeSnap(m_project.at("snap"));
					takeNudge(m_project.at("nudge"));
					m_quantize = engine::midi::quantizeSettingsFromJson(m_project.at("quantize"));
					resizeProjectChanged();
					showProject();
					showToolColor(); // the color set's first may be another now
				}
				if (std::exchange(m_stale, false))
					requestProject();
			});
	}

	void EventDisplay::showProject()
	{
		if (!m_project.is_object())
			return;
		if (m_resizePreview.is_null() && m_releasedPreview.is_null())
		{
			loadProject(m_project);
			return;
		}
		// While an edge is dragged, and after the release until the project shows the resize, the events as
		// event.previewResize says the release leaves them (#732). The previewed events take the project's place
		// while the display reads it and go back after, so that the whole project isn't copied for every answer
		// (#799).
		struct Saved
		{
			Json* slot = nullptr;
			Json value;
		};
		std::vector<Saved> saved;
		struct Restoring
		{
			std::vector<Saved>& saved;
			~Restoring()
			{
				for (auto each = saved.rbegin(); each != saved.rend(); ++each)
					*each->slot = std::move(each->value);
			}
			const Restoring restoring{saved};
			for (const Json* preview : {&m_releasedPreview, &m_resizePreview})
			{
				if (preview->is_null())
					continue;
				for (const char* kind : {"audioEvents", "audioParts", "midiParts"})
				{
					std::map<uint64_t, const Json*> previewed;
					for (const Json& item : preview->at(kind))
						previewed[item.at("id").get<uint64_t>()] = &item;
					for (Json& item : m_project.at(kind))
						if (const auto found = previewed.find(item.at("id").get<uint64_t>()); found != previewed.end())
						{
							saved.push_back({&item, std::move(item)});
							item = *found->second;
						}
				}
			}
			loadProject(m_project);
		}

		void
		EventDisplay::loadProject(const Json& project)
		{
			if (!alive()) // its document was loaded again, its elements freed
				return;
			if (!readTimeContext(project, m_time))
				logging::warning("The event display can't read the project's tempo or signatures");
			readMarkerMagnets(project);
			takeClickPatterns(project.value("metronome", Json::object()));
			showSnap();
			showRootKey(project);
			showStates(project);

			// A lane per track that isn't hidden, in the project's order.
			std::map<uint64_t, size_t> lanes;
			std::map<uint64_t, bool> linear;
			// The rows of each drum map's sounds by pitch, in its order from the top (the drum editor's), and the
			// tracks with a drum map.
			std::map<uint64_t, std::vector<int>> drumRows;
			// How notation shows each drum map's sounds, by pitch.
			std::map<uint64_t, std::shared_ptr<const std::vector<PartContents::DrumNotation>>> notations;
			for (const Json& map : project.value("drumMaps", Json::array()))
			{
				std::vector<int>& rows = drumRows[map.at("id").get<uint64_t>()];
				rows.assign(128, 0);
				int row = 0;
				for (const Json& pitch : map.at("order"))
					rows.at(pitch.get<size_t>()) = row++;
				notations[map.at("id").get<uint64_t>()] = drumNotation(map.at("sounds"));
			}
			std::map<uint64_t, uint64_t> drumTracks;
			std::map<uint64_t, uint64_t> parents;
			std::set<uint64_t> folded;           // folders whose tracks are hidden
			std::map<uint64_t, uint32_t> colors; // each track's color, 0 for the default
			m_tracks.clear();
			m_laneTracks.clear();
			m_laneTypes.clear();
			m_laneLinear.clear();
			m_laneAutomation.clear();
			m_laneTakes.clear();
			m_events.clear();
			m_independent.clear();
			m_hiddenEvents.clear();
			m_locked.clear();
			m_shared.clear();
			m_stretched.clear();
			m_grouped.clear();
			m_extended.clear();
			m_eventGroups.clear();
			m_audioSpans.clear();
			m_mutedPieces.clear();
			m_pieces.clear();
			m_fades.clear();
			readAutomation(project);
			// Each track's highest lane (#99), and the display lane of each lane of a track whose lanes show. The lane
			// of an audio event in an audio part is one of the part's, in the audio part editor, not one of the track.
			std::map<uint64_t, int> topLanes;
			for (const char* kind : {"audioEvents", "audioParts", "midiParts"})
				for (const Json& item : project.at(kind))
				{
					if (item.value("part", uint64_t{0}) != 0)
						continue;
					int& top = topLanes[item.at("track").get<uint64_t>()];
					top = std::max(top, item.value("lane", 0));
					if (const auto group = item.value("group", uint64_t{0}); group != 0)
						m_eventGroups[item.at("id").get<uint64_t>()] = group;
				}
			std::map<uint64_t, int> members;
			for (const auto& [id, group] : m_eventGroups)
				++members[group];
			for (const auto& [id, group] : m_eventGroups)
				if (members.at(group) > 1)
					m_grouped.insert(id);
			std::set<uint64_t> extendedClips;
			for (const Json& clip : project.at("clips"))
				if (const Json& processes = clip.at("processes");
					!processes.empty() && processes.back().at("type") == "extension")
					extendedClips.insert(clip.at("id").get<uint64_t>());
			std::map<std::pair<uint64_t, int>, size_t> takeLanes;
			std::set<uint64_t> lockedTracks; // a track's Lock locks all its events (reference manual p. 276)
			for (const Json& track : project.at("tracks"))
			{
				const auto id = track.at("id").get<uint64_t>();
				linear[id] = track.at("timeBase") == "linear";
				if (track.value("lock", false))
					lockedTracks.insert(id);
				if (const auto map = track.value("drumMap", uint64_t{0}); map != 0)
					drumTracks[id] = map;
				parents[id] = track.at("parent").get<uint64_t>();
				colors[id] = track.at("color").is_string() ? spanColor(track.at("color").get<std::string>()) : 0;
				if (m_hidden.count(id) != 0)
				{
					folded.insert(parents[id]);
					continue;
				}
				lanes[id] = m_tracks.size();
				m_tracks.push_back({static_cast<float>(trackHeight(id)), {}});
				m_laneTracks.push_back(id);
				m_laneTypes.push_back(track.at("type").get<std::string>());
				m_laneLinear.push_back(linear[id]);
				m_laneAutomation.push_back(0);
				m_laneTakes.push_back(-1);
				// Its lanes (#99), then its automation tracks below it (#121).
				const std::string type = track.at("type").get<std::string>();
				if (lanesShown(id) && (type == "audio" || type == "instrument" || type == "midi"))
					for (int take = 0; take <= topLanes[id]; ++take)
					{
						takeLanes[{id, take}] = m_tracks.size();
						m_tracks.push_back({static_cast<float>(ownHeight(id)), {}});
						m_laneTracks.push_back(id);
						m_laneTypes.push_back(type);
						m_laneLinear.push_back(linear[id]);
						m_laneAutomation.push_back(0);
						m_laneTakes.push_back(take);
					}
				for (const uint64_t lane : openLanes(id))
				{
					m_tracks.push_back({static_cast<float>(automationHeight(lane)), {}});
					m_laneTracks.push_back(id);
					m_laneTypes.emplace_back("automation");
					m_laneLinear.push_back(linear[id]);
					m_laneAutomation.push_back(lane);
					m_laneTakes.push_back(-1);
				}
			}
			deselectHiddenPoints();
			const auto seconds = [this](int64_t position, bool isLinear)
			{ return isLinear ? static_cast<double>(position) / m_time.sampleRate : m_time.tempo.toSeconds(position); };
			std::map<uint64_t, const Json*> media;
			for (const Json& file : project.at("media"))
				media[file.at("id").get<uint64_t>()] = &file;
			std::map<uint64_t, uint64_t> clipMedia;
			std::map<uint64_t, std::string> clipNames;
			for (const Json& clip : project.at("clips"))
			{
				clipMedia[clip.at("id").get<uint64_t>()] = clip.at("media").get<uint64_t>();
				clipNames[clip.at("id").get<uint64_t>()] = clip.value("name", std::string());
			}
			std::map<uint64_t, std::vector<int64_t>> clipHitpoints; // by clip, the hitpoints that count, in clip frames
			for (const Json& clip : project.at("clips"))
			{
				std::vector<int64_t> points;
				for (const Json& hitpoint : clip.value("hitpoints", Json::array()))
					if (hitpoint.value("active", false))
						points.push_back(hitpoint.at("position").get<int64_t>());
				clipHitpoints[clip.at("id").get<uint64_t>()] = std::move(points);
			}
			// The name an event shows (#1313): an audio event its own, with Append Clip Name to Event Name followed by
			// its clip's in brackets, or without one its clip's.
			m_namesAppended = m_display.appendClipName;
			const auto nameOf = [&clipNames, append = m_namesAppended](const Json& event)
			{
				std::string name = event.value("name", std::string());
				if (const auto clip = event.find("clip"); clip != event.end())
				{
					const auto found = clipNames.find(clip->get<uint64_t>());
					const std::string ofClip = found == clipNames.end() ? std::string() : found->second;
					if (name.empty())
						return ofClip;
					if (append)
						name += " (" + ofClip + ")";
				}
				return name;
			};
			m_folderData.assign(m_tracks.size(), {});
			std::map<size_t, std::vector<engine::FolderPart>> folderEvents; // by a folder's lane, what is inside it
			m_trackNames.assign(m_tracks.size(), {});
			m_trackContents.assign(m_tracks.size(), {});
			m_contentsHeights.clear();
			m_end = 0.0;
			// The display lane of an event's own lane, if its track's lanes show.
			const auto takeLane = [&takeLanes](const Json& event)
			{
				const auto found = takeLanes.find({event.at("track").get<uint64_t>(), event.value("lane", 0)});
				return found == takeLanes.end() ? std::optional<size_t>() : found->second;
			};
			// An event's own color, or else its track's (reference manual p. 114).
			const auto colorOf = [&colors](const Json& event)
			{
				const Json& own = event.at("color");
				return own.is_string() ? spanColor(own.get<std::string>()) : colors[event.at("track").get<uint64_t>()];
			};
			// With wholeSpan false, the track's lane gets no span for it: audio events and audio parts show there where
			// they are in front.
			const auto addEvent =
				[&](const Json& event, double start, double end, bool wholeSpan = true, bool midi = false)
			{
				const auto track = event.at("track").get<uint64_t>();
				const uint64_t id = event.at("id").get<uint64_t>();
				const bool mute = event.value("mute", false);
				const bool audio = event.contains("clip");
				const TimeSpan span{start, end - start, colorOf(event)};
				// The folders around the track show it as a data block.
				std::optional<size_t> folderLane;
				for (uint64_t folder = parents[track]; folder != 0; folder = parents[folder])
					if (const auto lane = lanes.find(folder); lane != lanes.end() &&
						(m_folderMode == "always" || (m_folderMode == "hideWhenExpanded" && folded.count(folder) != 0)))
					{
						m_folderData[lane->second].events.push_back(span);
						folderEvents[lane->second].push_back({samples(start), samples(end), {id}});
						folderLane = folderLane.value_or(lane->second);
					}
				if (lanes.count(track) == 0)
				{
					if (folderLane)
						m_hiddenEvents.push_back({id, *folderLane, start, end, mute, std::nullopt, false, audio, {},
							nameOf(event), track, linear[track], midi});
					return;
				}
				if (event.value("lock", false) || lockedTracks.count(track) != 0)
					m_locked.insert(id);
				if (event.value("shared", uint64_t{0}) != 0)
					m_shared.insert(id);
				if (wholeSpan)
				{
					m_tracks[lanes[track]].events.push_back(span);
					m_trackNames[lanes[track]].names.push_back({start, end - start, nameOf(event), id, mute});
				}
				m_events.push_back({id, lanes[track], start, end, mute, std::nullopt, !wholeSpan, audio, {},
					nameOf(event), track, linear[track], midi});
				if (const std::optional<size_t> taken = takeLane(event))
				{
					m_tracks[*taken].events.push_back(span);
					m_trackNames[*taken].names.push_back({start, end - start, nameOf(event), id, mute});
					m_events.push_back({id, *taken, start, end, mute, std::nullopt, false, audio, {}, nameOf(event),
						track, linear[track], midi});
				}
				m_end = std::max(m_end, end);
			};
			// Video events (#198) are only drawn for now, until the event commands can edit them: their span and name
			// on the video track's lane and their block in a folder's data, but not the selection or the folder parts.
			const auto drawVideoEvent = [&](const Json& event, double start, double end)
			{
				const auto track = event.at("track").get<uint64_t>();
				const TimeSpan span{start, end - start, colorOf(event)};
				for (uint64_t folder = parents[track]; folder != 0; folder = parents[folder])
					if (const auto lane = lanes.find(folder); lane != lanes.end() &&
						(m_folderMode == "always" || (m_folderMode == "hideWhenExpanded" && folded.count(folder) != 0)))
						m_folderData[lane->second].events.push_back(span);
				if (const auto lane = lanes.find(track); lane != lanes.end())
				{
					m_tracks[lane->second].events.push_back(span);
					m_trackNames[lane->second].names.push_back({start, end - start, nameOf(event), 0, false});
				}
				m_end = std::max(m_end, end);
			};
			// Audio parts (#471) show as parts; their events only as the waveforms within them, in the part's color
			// (#1312).
			using Place = std::tuple<bool, uint64_t, int64_t, uint64_t>;
			struct AudioPart
			{
				const Json* json = nullptr;
				double start = 0.0;
				double end = 0.0;
				uint32_t color = 0;
				bool independent = false; // it has events, and all of them are Independent (#1644)
				bool follows = false;     // one of them follows global transposition
				Place place;              // its event's in front
				std::vector<EventWaveforms::Event> waves;
			};
			std::map<uint64_t, AudioPart> audioParts;
			for (const Json& part : project.at("audioParts"))
			{
				const auto track = part.at("track").get<uint64_t>();
				const auto position = part.at("position").get<int64_t>();
				const double start = seconds(position, linear[track]);
				const double end = seconds(position + part.at("length").get<int64_t>(), linear[track]);
				audioParts[part.at("id").get<uint64_t>()] = {&part, start, end, colorOf(part), false, false, {}, {}};
			}
			std::vector<EventWaveforms::Event> waves;
			// Audio events in the order they are stacked, the one in front last, so that a click finds it (#99), and
			// audio parts where their event in front is (#2906), after all events in parts, whose waveforms they show.
			// With editing.treatMutedAudioLikeDeleted, muted ones play nothing and hide nothing (makePlaylist): they
			// come behind every other. Without it, they keep their place in the stack and silence what lies behind
			// them.
			struct Stacked
			{
				bool inPart = false;
				Place place;
				const Json* json = nullptr;
				bool isPart = false;
			};
			std::vector<Stacked> stacked;
			const bool asDeleted = m_treatMutedAudioLikeDeleted;
			for (const Json& event : project.at("audioEvents"))
			{
				const auto own = event.value("front", uint64_t{0});
				const auto id = event.at("id").get<uint64_t>();
				const Place place{!asDeleted || !event.value("mute", false), own != 0 ? own : id,
					event.value("rank", int64_t{0}), id};
				const auto part = audioParts.find(event.value("part", uint64_t{0}));
				stacked.push_back({part != audioParts.end(), place, &event, false});
				if (extendedClips.count(event.at("clip").get<uint64_t>()) != 0)
					m_extended.insert(part != audioParts.end() ? part->first : id);
				if (part != audioParts.end())
					part->second.place = std::max(part->second.place, place);
			}
			// A muted part's events are left out of playback (rendersnapshot.cpp's inPart), so it hides nothing either
			// way.
			for (auto& [id, part] : audioParts)
			{
				if (part.json->value("mute", false))
					std::get<0>(part.place) = false;
				stacked.push_back({false, part.place, part.json, true});
			}
			std::stable_sort(stacked.begin(), stacked.end(), [](const Stacked& a, const Stacked& b)
				{ return std::make_pair(!a.inPart, a.place) < std::make_pair(!b.inPart, b.place); });
			// What a track's lane shows of its audio events and audio parts: where none in front of them covers them.
			struct Piece
			{
				TimeSpan span;
				std::vector<EventWaveforms::Event> waves; // of the whole event or part
				bool mute = false;
				std::string name;
				uint64_t id = 0;
			};
			std::map<size_t, std::vector<Piece>> pieces; // by lane
			const auto cover = [&pieces](size_t lane, Piece piece)
			{
				std::vector<Piece> covered;
				for (const Piece& other : pieces[lane])
				{
					// What lies before it and after it stays.
					if (other.span.start < piece.span.start)
					{
						Piece before = other;
						before.span.length = std::min(other.span.end(), piece.span.start) - other.span.start;
						covered.push_back(std::move(before));
					}
					if (other.span.end() > piece.span.end())
					{
						Piece after = other;
						after.span.start = std::max(other.span.start, piece.span.end());
						after.span.length = other.span.end() - after.span.start;
						covered.push_back(std::move(after));
					}
				}
				covered.push_back(std::move(piece));
				pieces[lane] = std::move(covered);
			};
			for (const Stacked& entry : stacked)
			{
				const Json& event = *entry.json;
				if (entry.isPart)
				{
					const auto id = event.at("id").get<uint64_t>();
					const AudioPart& part = audioParts.at(id);
					addEvent(event, part.start, part.end, false);
					if (const auto lane = lanes.find(event.at("track").get<uint64_t>()); lane != lanes.end())
						cover(lane->second,
							{{part.start, part.end - part.start, part.color}, part.waves, event.value("mute", false),
								nameOf(event), id});
					continue;
				}
				const auto track = event.at("track").get<uint64_t>();
				const auto file = media.find(clipMedia[event.at("clip").get<uint64_t>()]);
				const double rate = file == media.end() ? 0.0 : file->second->at("sampleRate").get<double>();
				const double start = seconds(event.at("position").get<int64_t>(), linear[track]);
				// A warped event ends where its warp puts its end (playedLength, in project samples); its waveform is
				// drawn stretched evenly to fit, at waveRate clip frames a second.
				// ponytail: an even stretch, not the warp's own, until the waveforms follow the warp map.
				const auto played = event.find("playedLength");
				double length = rate > 0.0 ? event.at("length").get<double>() / rate : 0.0;
				if (played != event.end())
					length = played->get<double>() / m_time.sampleRate;
				const double waveRate =
					played != event.end() && length > 0.0 ? event.at("length").get<double>() / length : rate;
				m_audioSpans[event.at("id").get<uint64_t>()] = {track, start, start + length};
				const bool independent = event.value("globalTranspose", std::string()) == "independent"; // #1368
				if (const auto part = audioParts.find(event.value("part", uint64_t{0})); part != audioParts.end())
				{
					// The part shows the mark of Independent events (p. 421) when all its events are.
					part->second.follows = part->second.follows || !independent;
					part->second.independent = independent && !part->second.follows;
					if (played != event.end())
						m_stretched.insert(part->first);
					const double from = std::max(start, part->second.start);
					const double to = std::min(start + length, part->second.end);
					if (file != media.end() && rate > 0.0 && lanes.count(track) != 0 && to > from)
						part->second.waves.push_back(
							{event.at("id").get<uint64_t>(), lanes[track], {from, to - from, part->second.color},
								file->first, waveRate, file->second->at("channels").get<int>(),
								event.at("offset").get<int64_t>() +
									static_cast<int64_t>(std::llround((from - start) * waveRate))});
					continue;
				}
				addEvent(event, start, start + length, false);
				if (independent)
					m_independent.insert(event.at("id").get<uint64_t>());
				if (played != event.end())
					m_stretched.insert(event.at("id").get<uint64_t>());
				if (lanes.count(track) != 0)
				{
					Piece piece{{start, length, colorOf(event)}, {}, event.value("mute", false), nameOf(event),
						event.at("id").get<uint64_t>()};
					if (file != media.end() && rate > 0.0)
						piece.waves.push_back({event.at("id").get<uint64_t>(), lanes[track], piece.span, file->first,
							waveRate, file->second->at("channels").get<int>(), event.at("offset").get<int64_t>()});
					cover(lanes[track], std::move(piece));
				}

				// The snap point counts while it is inside the event.
				const Json& snapPoint = event.at("snapPoint");
				const double into = snapPoint.is_null() || rate <= 0.0
					? -1.0
					: (snapPoint.get<double>() - event.at("offset").get<double>()) / waveRate;
				for (auto shown = m_events.rbegin(); shown != m_events.rend() && shown->id == event.at("id"); ++shown)
					if (into >= 0.0 && into < length)
						shown->snapPoint = start + into;
				// The hitpoints that count inside the event, where they play (reference manual p. 636): the project
				// window shows them for the selected event.
				std::vector<double> hitpoints;
				if (waveRate > 0.0)
				{
					const auto counted = clipHitpoints.find(event.at("clip").get<uint64_t>());
					if (counted != clipHitpoints.end())
						for (const int64_t frame : counted->second)
						{
							const double at =
								(static_cast<double>(frame) - event.at("offset").get<double>()) / waveRate;
							if (at >= 0.0 && at < length)
								hitpoints.push_back(start + at);
						}
				}
				for (auto shown = m_events.rbegin(); shown != m_events.rend() && shown->id == event.at("id"); ++shown)
					shown->hitpoints = hitpoints;
				if (rate > 0.0)
					readFades(event, rate, waveRate);
				if (const std::optional<size_t> taken = takeLane(event); taken && file != media.end() && rate > 0.0)
					waves.push_back(
						{event.at("id").get<uint64_t>(), *taken, {start, length, colorOf(event)}, file->first, waveRate,
							file->second->at("channels").get<int>(), event.at("offset").get<int64_t>()});
			}
			for (const auto& [lane, shown] : pieces)
				for (const Piece& piece : shown)
				{
					m_tracks[lane].events.push_back(piece.span);
					m_trackNames[lane].names.push_back(
						{piece.span.start, piece.span.length, piece.name, piece.id, piece.mute});
					if (piece.mute)
						m_mutedPieces.emplace_back(lane, piece.span);
					m_pieces[piece.id].push_back(piece.span);
					for (EventWaveforms::Event wave : piece.waves)
					{
						const double from = std::max(wave.time.start, piece.span.start);
						const double to = std::min(wave.time.end(), piece.span.end());
						if (to <= from)
							continue;
						wave.offset += std::llround((from - wave.time.start) * wave.sampleRate);
						wave.time.start = from;
						wave.time.length = to - from;
						waves.push_back(wave);
					}
				}
			// The takes being recorded, over their tracks' lanes, until recording.added, recording.failed or a
			// recording.changed without tracks ends them.
			m_recordingShown = m_cursorSample;
			if (m_recording.is_object() && m_recording.value("tracks", Json::array()).is_array())
				for (const Json& recorded : m_recording.at("tracks"))
				{
					const auto track = recorded.at("track").get<uint64_t>();
					const auto lane = lanes.find(track);
					if (lane == lanes.end())
						continue;
					const uint32_t color = colors[track];
					if (recorded.contains("takes")) // a MIDI or instrument track
					{
						const auto map = drumTracks.find(track);
						const bool drums = map != drumTracks.end();
						showMidiTakes(recorded, lane->second, color, drums ? &drumRows[map->second] : nullptr,
							drums ? notations[map->second] : nullptr);
						continue;
					}
					for (const Json& file : recorded.value("files", Json::array()))
					{
						const auto recordingMedia = file.at("media").get<uint64_t>();
						const double rate = file.at("sampleRate").get<double>();
						const int channels = file.at("channels").get<int>();
						size_t index = 0;
						for (const Json& take : file.at("takes"))
						{
							const size_t ordinal = index++;
							const auto length = take.at("length").get<int64_t>();
							if (length <= 0)
								continue;
							uint64_t& id = m_recordingEventIds[{recordingMedia, ordinal}];
							if (id == 0)
								id = m_nextRecordingEventId++;
							const double start =
								static_cast<double>(take.at("position").get<int64_t>()) / m_time.sampleRate;
							const TimeSpan span{start, static_cast<double>(length) / rate, color};
							m_tracks[lane->second].events.push_back(span);
							m_end = std::max(m_end, start + span.length);
							EventWaveforms::Event wave;
							wave.id = id;
							wave.lane = lane->second;
							wave.time = span;
							wave.media = recordingMedia;
							wave.sampleRate = rate;
							wave.channels = channels;
							wave.offset = take.at("offset").get<int64_t>();
							waves.push_back(wave);
						}
					}
				}
			// Show Data on Tracks (reference manual p. 893): the automation tracks show the waveforms and the parts'
			// contents of their track's own lane behind their curves.
			const auto dataLane = [this, &lanes](size_t lane)
			{ return m_dataOnTracks && m_laneAutomation[lane] != 0 ? lanes.at(m_laneTracks[lane]) : lane; };
			const size_t ownWaves = waves.size();
			for (size_t lane = 0; lane < m_laneAutomation.size(); ++lane)
				for (size_t i = 0; dataLane(lane) != lane && i < ownWaves; ++i)
					if (waves[i].lane == dataLane(lane))
					{
						EventWaveforms::Event wave = waves[i];
						wave.lane = lane;
						waves.push_back(wave);
					}
			m_waveforms->setEvents(waves);
			for (const auto& [id, part] : audioParts)
				if (part.independent)
					m_independent.insert(id);
			std::map<uint64_t, engine::Pattern> patterns;
			for (const Json& item : project.value("patterns", Json::array()))
			{
				engine::Pattern pattern = engine::midi::patternFromJson(item, engine::Pattern{});
				patterns[pattern.id] = std::move(pattern);
			}
			const std::string projectRootKey = project.value("rootKey", std::string());
			for (const Json& part : project.at("midiParts"))
			{
				const auto track = part.at("track").get<uint64_t>();
				const auto position = part.at("position").get<int64_t>();
				const double start = seconds(position, linear[track]);
				const double end = seconds(position + part.at("length").get<int64_t>(), linear[track]);
				addEvent(part, start, end, true, true);
				if (part.value("globalTranspose", std::string()) == "independent")
					m_independent.insert(part.at("id").get<uint64_t>());
				// What it holds, in seconds (#1313): notes and the other events at their ticks from the part's start.
				PartContents::Part contents{start, end - start, {}, {}, drumTracks.count(track) != 0, {}};
				contents.id = part.at("id").get<uint64_t>();
				contents.muted = part.value("mute", false);
				if (const auto map = drumTracks.find(track); map != drumTracks.end())
				{
					contents.drumRows = drumRows[map->second];
					contents.percussion = notations[map->second];
				}
				const auto from = m_time.tempo.toTicks(start);
				const std::string partRootKey = part.value("rootKey", std::string());
				contents.keySignature = keySignatureForRoot(partRootKey.empty() ? projectRootKey : partRootKey);
				const time::TimeSignature signature = m_time.signatures.signatureAt(from);
				contents.beats = signature.numerator;
				contents.beatType = signature.denominator;
				const auto pattern = patterns.find(part.value("pattern", uint64_t{0}));
				if (pattern != patterns.end())
				{
					// A pattern event plays the pattern's steps over and over (#181, #1830).
					const auto length = m_time.tempo.toTicks(end) - from;
					const auto offset = part.value("patternOffset", int64_t{0});
					for (const auto& [id, note] : engine::midi::patternNotes(pattern->second, offset, length))
					{
						const auto at = from + note.position;
						const double noteStart = m_time.tempo.toSeconds(at);
						contents.notes.push_back({noteStart, m_time.tempo.toSeconds(at + note.length) - noteStart,
							static_cast<int>(note.pitch), at, note.length});
					}
				}
				else if (const auto notes = part.find("notes"); notes != part.end())
				{
					for (const Json& note : *notes)
					{
						const auto noteLength = note.at("length").get<int64_t>();
						const auto at = from + note.at("position").get<int64_t>();
						const double noteStart = m_time.tempo.toSeconds(at);
						contents.notes.push_back({noteStart, m_time.tempo.toSeconds(at + noteLength) - noteStart,
							note.at("pitch").get<int>(), at, noteLength});
					}
				}
				if (const auto controllers = part.find("controllers"); controllers != part.end())
					for (const Json& controller : *controllers)
						contents.controllers.push_back(
							{m_time.tempo.toSeconds(from + controller.at("position").get<int64_t>()),
								controller.value("value", 1.0)});
				std::sort(contents.notes.begin(), contents.notes.end(),
					[](const PartContents::Note& a, const PartContents::Note& b) { return a.start < b.start; });
				std::sort(contents.controllers.begin(), contents.controllers.end(),
					[](const PartContents::Controller& a, const PartContents::Controller& b)
					{ return a.position < b.position; });
				if (const auto lane = lanes.find(track); lane != lanes.end())
					m_trackContents[lane->second].parts.push_back(contents);
				if (const std::optional<size_t> taken = takeLane(part))
					m_trackContents[*taken].parts.push_back(contents);
			}
			// Video events (#198): a block on the video track, named after its media file; they can't be selected or
			// edited yet. The pictures themselves come when a codec library decodes them.
			const Json videoEvents = project.value("videoEvents", Json::array());
			std::set<uint64_t> videoMedia;
			for (const Json& item : videoEvents)
				videoMedia.insert(item.at("media").get<uint64_t>());
			std::map<uint64_t, std::string> videoMediaNames;
			if (!videoMedia.empty())
				for (const Json& poolEntry : project.at("media"))
					if (const auto id = poolEntry.at("id").get<uint64_t>(); videoMedia.count(id) != 0)
						videoMediaNames[id] =
							std::filesystem::u8path(poolEntry.at("path").get<std::string>()).filename().u8string();
			for (const Json& item : videoEvents)
			{
				Json event = item;
				event["name"] = videoMediaNames[item.at("media").get<uint64_t>()];
				event["color"] = nullptr;
				const auto track = event.at("track").get<uint64_t>();
				const double start = seconds(event.at("position").get<int64_t>(), linear[track]);
				const double end = seconds(event.at("end").get<int64_t>(), linear[track]);
				drawVideoEvent(event, start, end);
			}
			for (std::vector<EventLanes::Lane>* list : {&m_tracks, &m_folderData})
				for (EventLanes::Lane& lane : *list)
					std::sort(lane.events.begin(), lane.events.end(),
						[](const TimeSpan& a, const TimeSpan& b) { return a.start < b.start; });
			for (EventNames::Lane& lane : m_trackNames)
				std::stable_sort(lane.names.begin(), lane.names.end(),
					[](const EventNames::Name& a, const EventNames::Name& b) { return a.start < b.start; });
			for (PartContents::Lane& lane : m_trackContents)
				std::stable_sort(lane.parts.begin(), lane.parts.end(),
					[](const PartContents::Part& a, const PartContents::Part& b) { return a.start < b.start; });
			for (size_t lane = 0; lane < m_laneAutomation.size(); ++lane)
				if (dataLane(lane) != lane)
					m_trackContents[lane] = m_trackContents[dataLane(lane)];
			// The folder parts (#2910): the blocks joined.
			m_folderParts.clear();
			for (auto& [lane, inside] : folderEvents)
				for (engine::FolderPart& part : engine::joinFolderParts(std::move(inside)))
					m_folderParts.push_back({lane, static_cast<double>(part.start) / m_time.sampleRate,
						static_cast<double>(part.end) / m_time.sampleRate, std::move(part.events)});
			// Events that are gone leave the selection.
			std::set<uint64_t> there;
			for (const Shown* shown : selectable())
				there.insert(shown->id);
			std::vector<uint64_t> selection;
			for (const uint64_t id : m_selection)
				if (there.count(id) != 0)
					selection.push_back(id);
			m_selection = std::move(selection);
			if (!std::binary_search(m_selection.begin(), m_selection.end(), m_curveEvent))
				m_curvePoints.clear(); // the selected curve points go with their event
			setLanes();
			showSelection();
			m_length = project.value("length", g_defaultProjectLength);
			// The ruler shows the snap settings' format (#413), which the project keeps and the engine switches when
			// the project setup's time format changes (reference manual p. 69).
			showRuler(); // the tempo, signatures, frame rate or start time may have changed
			setCursor(m_cursorSample);
			apply();
		}

		void EventDisplay::setLanes()
		{
			if (!alive())
				return;
			std::vector<EventLanes::Lane> lanes = m_tracks;
			std::vector<TimeSpan> all;
			m_laneTops.assign(1, 0.0);
			// Muted and selected events again over them, for the style sheets to show; selected ones where a drag
			// moves them.
			std::vector<EventLanes::Lane> muted;
			for (size_t i = 0; i < lanes.size(); ++i)
			{
				// Only the track's own lane holds its in-place editor (#131), not its lanes (#99).
				double height =
					m_laneAutomation[i] != 0 ? automationHeight(m_laneAutomation[i]) : trackHeight(m_laneTracks[i]);
				if (m_laneTakes[i] >= 0)
					height = ownHeight(m_laneTracks[i]);
				lanes[i].height = static_cast<float>(height * m_view.trackZoom);
				m_laneTops.push_back(m_laneTops.back() + lanes[i].height);
				muted.push_back({lanes[i].height, {}});
				all.insert(all.end(), lanes[i].events.begin(), lanes[i].events.end());
			}
			std::vector<EventLanes::Lane> selected = muted;
			std::vector<EventLanes::Lane> snapPoints = muted;
			std::vector<EventLanes::Lane> folders = m_folderData;
			for (size_t i = 0; i < folders.size() && i < lanes.size(); ++i)
				folders[i].height = lanes[i].height;
			for (const auto& [lane, piece] : m_mutedPieces)
				if (lane < muted.size())
					muted[lane].events.push_back({piece.start, piece.length});
			// Shows a selected event on a lane, and a repeat drag's copies after the selection, back to back; from the
			// first copy on, only those.
			const std::optional<TimeSpan> repeated = m_drag == Drag::Repeat ? selectionBlock() : std::nullopt;
			const int copies = repeated ? m_repeatCount : 0;
			const double step = repeated.value_or(TimeSpan{}).length;
			const auto show = [&selected, copies, step](size_t lane, const TimeSpan& span, int first = 0)
			{
				for (int copy = first; copy <= copies; ++copy)
					selected[lane].events.push_back({span.start + (copy * step), span.length});
			};
			// Folder parts whose events are all selected, where a drag moves them, and of the others the selected
			// events that a folded folder hides, so that no selection is invisible; they stay on their folder's lane.
			if (!m_selection.empty() && !m_folderParts.empty())
			{
				std::map<uint64_t, TimeSpan> moved;
				std::map<uint64_t, size_t> hidden; // the lane of the folder that shows them
				for (const Shown* shown : selectedEvents())
				{
					moved[shown->id] = movedSpan(*shown);
					if (shown->track != m_laneTracks[shown->lane])
						hidden[shown->id] = shown->lane;
				}
				for (const FolderPart& part : m_folderParts)
				{
					if (part.lane >= selected.size())
						continue;
					if (!std::includes(m_selection.begin(), m_selection.end(), part.events.begin(), part.events.end()))
					{
						for (const uint64_t id : part.events)
							if (const auto found = hidden.find(id); found != hidden.end() && found->second == part.lane)
								show(part.lane, moved.at(id));
						continue;
					}
					TimeSpan whole = moved.at(part.events.front());
					for (const uint64_t id : part.events)
					{
						const TimeSpan& each = moved.at(id);
						const double end = std::max(whole.end(), each.end());
						whole.start = std::min(whole.start, each.start);
						whole.length = end - whole.start;
					}
					show(part.lane, whole);
				}
			}
			for (const Shown& shown : m_events)
			{
				if (shown.mute && !shown.onTrackLane)
					muted[shown.lane].events.push_back({shown.start, shown.end - shown.start});
				// ponytail: where the event is, not where a drag shows it.
				if (shown.snapPoint)
					snapPoints[shown.lane].events.push_back({*shown.snapPoint, 0.0});
				const auto lane = static_cast<int64_t>(shown.lane) + (m_drag == Drag::Events ? m_dragLanes : 0);
				if (std::binary_search(m_selection.begin(), m_selection.end(), shown.id) && lane >= 0 &&
					lane < static_cast<int64_t>(selected.size()))
				{
					// On its track's lane where it shows, but where a drag moves it, whole.
					const auto at = static_cast<size_t>(lane);
					const bool whole = !shown.onTrackLane || (m_drag == Drag::Events && m_dragMoved);
					if (const auto pieces = m_pieces.find(shown.id); !whole && pieces != m_pieces.end())
						for (const TimeSpan& piece : pieces->second)
							selected[at].events.push_back({piece.start, piece.length});
					show(at, movedSpan(shown), whole ? 0 : 1);
				}
			}
			for (std::vector<EventLanes::Lane>* overlay : {&muted, &selected, &snapPoints})
				for (EventLanes::Lane& lane : *overlay)
					std::sort(lane.events.begin(), lane.events.end(),
						[](const TimeSpan& a, const TimeSpan& b) { return a.start < b.start; });
			m_mutedLanes->setLanes(std::move(muted));
			m_selectedLanes->setLanes(std::move(selected));
			m_snapPoints->setLanes(std::move(snapPoints));
			m_folderLanes->setLanes(std::move(folders));
			showNamesAndContents(lanes);
			m_lanes->setLanes(std::move(lanes));
			// The overview line has every event in one row, as high as the line is.
			std::sort(all.begin(), all.end(), [](const TimeSpan& a, const TimeSpan& b) { return a.start < b.start; });
			std::vector<EventLanes::Lane> overview{{10000.0F, std::move(all)}};
			m_overviewEvents->setLanes(std::move(overview));
			showFades();
			showAutomationLanes();
			showPointer();
			placeHitpoints();
			showDragInfo();
		}

		TimeSpan EventDisplay::movedSpan(const Shown& shown) const
		{
			const double length = shown.end - shown.start;
			if (m_drag != Drag::Events || !m_dragMoved)
				return {shown.start, length};
			if (!m_dragTicks)
				return {shown.start + (m_dragDx * m_view.scale), length};
			const double start = m_time.tempo.toSeconds(m_time.tempo.toTicks(shown.start) + *m_dragTicks);
			return {start,
				shown.audio ? length : m_time.tempo.toSeconds(m_time.tempo.toTicks(shown.end) + *m_dragTicks) - start};
		}

		void EventDisplay::followTransport(const Json& status, engine::RequestId request)
		{
			// The cursor that a nudge moved goes on from where it is, not from where an older nudge's echo says (#569).
			if (request != 0 && request < m_nudged)
				return;
			setCursor(status.at("position").get<int64_t>());
			m_left = status.value("left", m_left);
			m_right = status.value("right", m_right);
			m_cycle = status.value("cycle", m_cycle);
			m_punch = {status.value("punchInPosition", m_punch[0]), status.value("punchOutPosition", m_punch[1])};
			m_punchLocked = status.value("lockPunchToLocators", m_punchLocked);
			const bool playing = status.at("playing").get<bool>();
			if (playing && !m_position)
			{
				m_position = m_binding.watch<int64_t>(
					m_root.get(), [this] { return m_engine.playbackPosition(); },
					[this](const int64_t& sample)
					{
						setCursor(sample);
						growMidiTakes();
						follow();
					});
			}
			else if (!playing)
			{
				m_position.reset();
				m_suspended = false;
			}
			m_playing = playing;
			follow();
			apply();
			showAutoScroll();
		}

		void EventDisplay::growMidiTakes()
		{
			// As often as recording.changed tells of the audio takes, which show the project again too.
			if (std::abs(m_cursorSample - m_recordingShown) >= 2048 && m_recording.is_object() &&
				std::any_of(m_recording.at("tracks").begin(), m_recording.at("tracks").end(),
					[](const Json& track) { return track.value("recording", false); }))
				showProject();
		}

		void EventDisplay::showMidiTakes(const Json& recorded, size_t lane, uint32_t color,
			const std::vector<int>* drumRows,
			const std::shared_ptr<const std::vector<PartContents::DrumNotation>>& percussion)
		{
			const auto track = recorded.at("track").get<uint64_t>();
			const Json& takes = recorded.at("takes");
			const bool goesOn = recorded.value("recording", false) && m_playing;
			const auto seconds = [this](int64_t position) { return static_cast<double>(position) / m_time.sampleRate; };
			// Where an item of the last take ends that goes on: at the project cursor.
			const auto endOf = [this](const Json& item, bool open)
			{
				const auto end = item.at("position").get<int64_t>() + item.at("length").get<int64_t>();
				return open ? std::max(end, m_cursorSample) : end;
			};
			for (size_t index = 0; index < takes.size(); ++index)
			{
				const Json& take = takes[index];
				const double start = seconds(take.at("position").get<int64_t>());
				const double end = seconds(endOf(take, goesOn && index + 1 == takes.size()));
				if (end <= start)
					continue;
				m_tracks[lane].events.push_back({start, end - start, color});
				m_end = std::max(m_end, end);
				PartContents::Part contents{start, end - start, {}, {}, drumRows != nullptr, {}};
				uint64_t& id = m_recordingEventIds[{track, index}];
				if (id == 0)
					id = m_nextRecordingEventId++;
				contents.id = id;
				if (drumRows != nullptr)
					contents.drumRows = *drumRows;
				contents.percussion = percussion;
				const time::TimeSignature signature = m_time.signatures.signatureAt(m_time.tempo.toTicks(start));
				contents.beats = signature.numerator;
				contents.beatType = signature.denominator;
				for (const Json& note : recorded.at("notes"))
				{
					if (note.value("take", size_t{0}) != index)
						continue;
					const double noteStart = seconds(note.at("position").get<int64_t>());
					const double noteEnd = seconds(endOf(note, goesOn && note.value("held", false)));
					const auto at = m_time.tempo.toTicks(noteStart);
					contents.notes.push_back({noteStart, noteEnd - noteStart, note.at("pitch").get<int>(), at,
						m_time.tempo.toTicks(noteEnd) - at});
				}
				for (const Json& controller : recorded.at("controllers"))
					if (controller.value("take", size_t{0}) == index)
						contents.controllers.push_back(
							{seconds(controller.at("position").get<int64_t>()), controller.value("value", 1.0)});
				std::sort(contents.notes.begin(), contents.notes.end(),
					[](const PartContents::Note& a, const PartContents::Note& b) { return a.start < b.start; });
				std::sort(contents.controllers.begin(), contents.controllers.end(),
					[](const PartContents::Controller& a, const PartContents::Controller& b)
					{ return a.position < b.position; });
				m_trackContents[lane].parts.push_back(std::move(contents));
			}
		}

		void EventDisplay::setCursor(int64_t sample)
		{
			m_cursorSample = sample;
			m_cursor = static_cast<double>(sample) / m_time.sampleRate;
			if (alive())
				m_cursorLine->SetProperty(Rml::PropertyId::Left, dp((m_cursor - m_view.start) / m_view.scale));
		}

		std::optional<std::pair<uint64_t, int64_t>> EventDisplay::trackAt(float x, float y) const
		{
			if (!alive())
				return std::nullopt;
			const double across = dpFrom(*m_lanes, x);
			const double down = (y - m_lanes->GetAbsoluteTop()) / dpRatio();
			if (across < 0.0 || down < 0.0 || across > width() || down > height())
				return std::nullopt;
			const size_t lane = laneAt(down + m_view.top);
			if (lane >= m_laneTracks.size())
				return std::nullopt;
			const double seconds = std::max(m_view.start + (across * m_view.scale), 0.0);
			return std::make_pair(
				m_laneTracks[lane], static_cast<int64_t>(std::llround(m_time.tempo.toTicks(seconds))));
		}

		bool EventDisplay::dropPhrase(uint64_t track, float x, float y)
		{
			if (!alive() || track == 0)
				return false;
			const std::optional<std::pair<uint64_t, int64_t>> drop = trackAt(x, y);
			if (!drop)
				return false;
			m_binding.send(
				"sampler.slicePhrase", {{"track", track}, {"target", drop->first}, {"position", drop->second}});
			return true;
		}

		void EventDisplay::followChordPads(const Json& pads)
		{
			m_stepInput = pads.value("stepInput", false);
			m_stepTicks = pads.value("stepPosition", int64_t{0});
			placeStepCursor();
		}

		void EventDisplay::placePunchHandles()
		{
			if (!alive())
				return;
			for (size_t i = 0; i < m_punchHandles.size(); ++i)
			{
				Rml::Element* handle = m_punchHandles.at(i);
				handle->SetClass("hidden", m_punchLocked);
				const double seconds = static_cast<double>(m_punch.at(i)) / m_time.sampleRate;
				handle->SetProperty(Rml::PropertyId::Left, dp((seconds - m_view.start) / m_view.scale));
			}
		}

		void EventDisplay::placeLocators()
		{
			if (!alive())
				return;
			const auto x = [this](int64_t sample)
			{ return ((static_cast<double>(sample) / m_time.sampleRate) - m_view.start) / m_view.scale; };
			m_locatorHandles[0]->SetProperty(Rml::PropertyId::Left, dp(x(m_left)));
			m_locatorHandles[1]->SetProperty(Rml::PropertyId::Left, dp(x(m_right)));
			// Only as far as the view, since a range far wider than it loses its edges in a float.
			const double left = std::clamp(x(std::min(m_left, m_right)), -1.0, width() + 1.0);
			const double right = std::clamp(x(std::max(m_left, m_right)), -1.0, width() + 1.0);
			for (Rml::Element* range : {m_locatorRange, m_locatorArea})
			{
				range->SetProperty(Rml::PropertyId::Left, dp(left));
				range->SetProperty(Rml::PropertyId::Width, dp(right - left));
				range->SetClass("shown", m_left != m_right);
			}
			for (Rml::Element* element : {m_locatorRange, m_locatorArea, m_locatorHandles[0], m_locatorHandles[1]})
			{
				element->SetClass("cycle", m_cycle);
				element->SetClass("reversed", m_right < m_left); // cycle mode skips the range
			}
		}

		void EventDisplay::placeStepCursor()
		{
			if (!alive() || m_stepCursor == nullptr)
				return;
			if (m_stepCursor->IsClassSet("hidden") == m_stepInput)
				m_stepCursor->SetClass("hidden", !m_stepInput);
			const double seconds = m_time.tempo.toSeconds(m_stepTicks);
			if (m_stepInput)
				m_stepCursor->SetProperty(Rml::PropertyId::Left, dp((seconds - m_view.start) / m_view.scale));
		}

		void EventDisplay::follow()
		{
			const double visible = visibleLength();
			if (!m_autoScroll.on() || m_suspended || !m_playing || !(visible > 0.0))
				return;
			if (m_autoScroll.mode() == AutoScrollMode::Stationary)
				scrollTo(m_cursor - (visible / 2.0));
			else if (m_cursor < m_view.start || m_cursor >= m_view.start + visible)
				scrollTo(m_cursor);
		}

		void EventDisplay::remember()
		{
			m_undo.push_back(m_view);
			m_redo.clear();
		}

		void EventDisplay::zoomAround(double factor, double time, double x)
		{
			TimelineView view = m_view;
			view.scale = std::clamp(view.scale * factor, g_minScale, g_maxScale);
			view.start = time - (x * view.scale);
			setView(view);
		}

		void EventDisplay::zoomVertically(double factor)
		{
			TimelineView view = m_view;
			view.trackZoom = std::clamp(view.trackZoom * factor, g_minTrackZoom, g_maxTrackZoom);
			setView(view);
		}

		void EventDisplay::zoomIn()
		{
			remember();
			const double x = (m_cursor - m_view.start) / m_view.scale;
			zoomAround(1.0 / g_zoomStep, m_cursor, x >= 0.0 && x <= width() ? x : width() / 2.0);
		}

		void EventDisplay::zoomOut()
		{
			remember();
			const double x = (m_cursor - m_view.start) / m_view.scale;
			zoomAround(g_zoomStep, m_cursor, x >= 0.0 && x <= width() ? x : width() / 2.0);
		}

		void EventDisplay::zoomInVertically()
		{
			remember();
			zoomVertically(g_verticalZoomStep);
		}

		void EventDisplay::zoomOutVertically()
		{
			remember();
			zoomVertically(1.0 / g_verticalZoomStep);
		}

		void EventDisplay::zoomFull()
		{
			zoomTo(0.0, projectLength());
		}

		void EventDisplay::zoomTo(double from, double to)
		{
			if (!(to > from) || !(width() > 0.0))
				return;
			remember();
			TimelineView view = m_view;
			view.start = from;
			view.scale = std::clamp((to - from) / width(), g_minScale, g_maxScale);
			setView(view);
		}

		void EventDisplay::zoomToSelection(bool vertically)
		{
			const std::optional<SelectionBounds> bounds = selectionBounds();
			if (!bounds || bounds->end <= bounds->start || !(width() > 0.0))
				return;
			remember();
			TimelineView view = m_view;
			const double start = static_cast<double>(bounds->start) / m_time.sampleRate;
			const double end = static_cast<double>(bounds->end) / m_time.sampleRate;
			const double margin = (end - start) * g_selectionMargin;
			view.start = std::max(start - margin, 0.0);
			view.scale = std::clamp((end + margin - view.start) / width(), g_minScale, g_maxScale);
			if (vertically)
			{
				// From the first to the last lane of the range's tracks or of the selected events.
				double top = m_laneTops.back();
				double bottom = 0.0;
				const auto reach = [this, &top, &bottom](size_t lane)
				{
					top = std::min(top, m_laneTops[lane]);
					bottom = std::max(bottom, m_laneTops[lane + 1]);
				};
				if (m_range && rangeHasLength())
				{
					for (size_t lane = 0; lane < m_laneTracks.size(); ++lane)
						if (std::find(m_range->tracks.begin(), m_range->tracks.end(), m_laneTracks[lane]) !=
							m_range->tracks.end())
							reach(lane);
				}
				else
				{
					for (const Shown* shown : selectedEvents())
						reach(shown->lane);
				}
				const double above = height() * g_selectionMargin;
				if (bottom > top && height() > 0.0)
				{
					view.trackZoom = std::clamp(
						m_view.trackZoom * (height() - (2.0 * above)) / (bottom - top), g_minTrackZoom, g_maxTrackZoom);
					view.top = (top * view.trackZoom / m_view.trackZoom) - above;
				}
			}
			setView(view);
		}

		bool EventDisplay::undoZoom()
		{
			if (m_undo.empty())
				return false;
			m_redo.push_back(m_view);
			setView(m_undo.back());
			m_undo.pop_back();
			return true;
		}

		bool EventDisplay::redoZoom()
		{
			if (m_redo.empty())
				return false;
			m_undo.push_back(m_view);
			setView(m_redo.back());
			m_redo.pop_back();
			return true;
		}

		void EventDisplay::scrollTo(double start)
		{
			TimelineView view = m_view;
			view.start = start;
			setView(view);
		}

		void EventDisplay::scrollVertically(double top)
		{
			TimelineView view = m_view;
			view.top = top;
			setView(view);
		}

		void EventDisplay::setLinkedRange(double start, double length)
		{
			const double width = this->width();
			if (!(width > 0.0) || !(length > 0.0))
				return;
			TimelineView view = m_view;
			view.start = start;
			view.scale = std::clamp(length / width, g_minScale, g_maxScale);
			setView(view);
		}

		void EventDisplay::setView(TimelineView view)
		{
			view.start = std::max(view.start, 0.0); // nothing before the project start
			const bool heights = view.trackZoom != m_view.trackZoom;
			m_view.trackZoom = view.trackZoom;
			if (heights)
				setLanes();
			view.top = std::clamp(view.top, 0.0, std::max(0.0, m_laneTops.back() - height()));
			m_view = view;
			apply();
			showPointer(); // what's under a mouse that stays where it was
		}

		void EventDisplay::apply()
		{
			if (!alive())
				return;
			for (Rml::Element* canvas : {static_cast<Rml::Element*>(m_ruler), static_cast<Rml::Element*>(m_lanes),
					 static_cast<Rml::Element*>(m_mutedLanes), static_cast<Rml::Element*>(m_selectedLanes),
					 static_cast<Rml::Element*>(m_fadeLines), static_cast<Rml::Element*>(m_contents),
					 static_cast<Rml::Element*>(m_mutedContents), static_cast<Rml::Element*>(m_names),
					 static_cast<Rml::Element*>(m_mutedNames), static_cast<Rml::Element*>(m_gridLines),
					 static_cast<Rml::Element*>(m_snapPoints)})
			{
				canvas->SetAttribute("start", m_view.start);
				canvas->SetAttribute("scale", m_view.scale);
			}
			for (EventLanes* canvas : m_accentLines)
			{
				canvas->SetAttribute("start", m_view.start);
				canvas->SetAttribute("scale", m_view.scale);
			}
			for (Rml::Element* canvas : {static_cast<Rml::Element*>(m_lanes), static_cast<Rml::Element*>(m_mutedLanes),
					 static_cast<Rml::Element*>(m_selectedLanes), static_cast<Rml::Element*>(m_fadeLines),
					 static_cast<Rml::Element*>(m_contents), static_cast<Rml::Element*>(m_mutedContents),
					 static_cast<Rml::Element*>(m_names), static_cast<Rml::Element*>(m_mutedNames),
					 static_cast<Rml::Element*>(m_snapPoints)})
				canvas->SetAttribute("scroll-top", m_view.top);
			m_waveforms->show({m_view.start, m_view.scale, m_view.top, m_laneTops, width(), height(), dpRatio(),
				static_cast<double>(m_display.dataHeight), m_display.waveformBrightness / 100.0});
			setCursor(m_cursorSample);
			placeStepCursor();
			placePunchHandles();
			placeLocators();
			showRange();
			placeAutomation();
			placeCurveEditor();
			placePartMarks();
			placeCuttingPositions();
			placeHitpoints();
			showGrid();

			// The overview line shows the whole project, and the view as a rectangle.
			const double across = m_overview->GetClientWidth() / dpRatio();
			const double length = overviewLength();
			if (across > 0.0)
			{
				m_overviewEvents->SetAttribute("scale", length / across);
				m_overviewView->SetProperty(Rml::PropertyId::Left, dp(m_view.start / length * across));
				m_overviewView->SetProperty(Rml::PropertyId::Width, dp(visibleLength() / length * across));
			}
			for (const std::function<void()>& listener : m_viewListeners)
				listener();
			if (m_layoutListener)
				m_layoutListener();
		}

		void EventDisplay::placePartMarks()
		{
			std::vector<const Shown*> marked;
			std::string rml;
			for (const Shown& shown : m_events)
			{
				if (shown.lane + 1 >= m_laneTops.size())
					continue;
				std::string marks;
				for (const auto& [ids, kind, icon] : {std::tuple{&m_extended, "extension", "part-extension"},
						 std::tuple{&m_stretched, "stretched", "part-stretched"},
						 std::tuple{&m_independent, "independent", "part-independent"},
						 std::tuple{&m_grouped, "grouped", "part-grouped"},
						 std::tuple{&m_locked, "locked", "general-lock"},
						 std::tuple{&m_shared, "shared", "general-link"}})
					if (ids->count(shown.id) != 0)
						marks += std::string(R"(<div class="part-mark )") + kind + R"(" part=")" +
							std::to_string(shown.id) + R"("><svg class="icon" src="../icons/)" + icon +
							R"(.svg"/></div>)";
				if (marks.empty())
					continue;
				marked.push_back(&shown);
				rml += R"(<div class="part-marks-of">)" + marks + "</div>";
			}
			if (rml != m_partMarksRml)
			{
				m_partMarksRml = rml;
				m_partMarks->SetInnerRML(rml);
			}
			// Each event's marks end at its right end, inside the inset events as their top is (#1332).
			const double scale = m_view.scale > 0.0 ? m_view.scale : g_minScale;
			const Rml::Property* insetProperty = m_lanes->GetProperty("event-inset");
			const double inset = insetProperty == nullptr
				? 0.0
				: static_cast<double>(m_lanes->ResolveLength(insetProperty->GetNumericValue())) / dpRatio();
			for (size_t i = 0; i < marked.size(); ++i)
				if (Rml::Element* marks = m_partMarks->GetChild(static_cast<int>(i)))
				{
					marks->SetProperty(Rml::PropertyId::Right, dp(width() - ((marked[i]->end - m_view.start) / scale)));
					marks->SetProperty(Rml::PropertyId::Top, dp((m_laneTops[marked[i]->lane] - m_view.top) + inset));
				}
		}

		void EventDisplay::showGrid()
		{
			if (!alive())
				return;
			// Lines over the view and a view's width each side of it, in blocks of the view's width, so that scrolling
			// builds them again only once a block.
			std::vector<TimeSpan> lines;
			std::vector<time::Samples> samplesAt; // where each line is
			const double visible = visibleLength();
			if (visible > 0.0)
			{
				const double block = std::floor(m_view.start / visible) * visible;
				const double from = std::max(0.0, block - visible);
				const double to = block + (3.0 * visible);
				const engine::GridType type = m_snap.grid();
				const engine::SnapGrid grid = snapGrid();
				const auto seconds = [this](const time::Position& line)
				{
					return static_cast<double>(time::toSamples(line, m_time.tempo, m_time.sampleRate)) /
						m_time.sampleRate;
				};
				time::Position line = engine::nearestGridLine(type, grid, samples(from));
				for (double at = seconds(line); at <= to && lines.size() < g_maxGridLines;)
				{
					if (at >= from)
					{
						lines.push_back({at, 0.0});
						samplesAt.push_back(time::toSamples(line, m_time.tempo, m_time.sampleRate));
					}
					// The line nearest a step on, so that swing and bars of other lengths stay on the grid.
					time::Position step = line;
					step.value += engine::gridStep(type, grid, samples(at)).value;
					time::Position next =
						engine::nearestGridLine(type, grid, time::toSamples(step, m_time.tempo, m_time.sampleRate));
					if (seconds(next) <= at)
						next = step;
					const double nextAt = seconds(next);
					if ((nextAt - at) / m_view.scale < g_minGridLineDistance) // too close to see apart: none
					{
						lines.clear();
						samplesAt.clear();
						break;
					}
					line = next;
					at = nextAt;
				}
			}
			// The lines on a click of the metronome show its accent there (reference manual p. 320): the click pattern
			// of the signature event or of the signature, or the default one; a muted click's line stays as it is.
			std::array<std::vector<TimeSpan>, 4> accented;
			if (m_snap.clickPatternEmphasis && !lines.empty())
			{
				std::map<time::Samples, int> clicks;
				const engine::metronome::ProjectTimeline timeline{m_time.tempo, m_time.signatures, m_time.sampleRate};
				engine::metronome::clicksIn(timeline, m_clickPatterns, samplesAt.front(), samplesAt.back() + 1,
					[&clicks](time::Samples position, int accent) { clicks.emplace(position, accent); });
				std::vector<TimeSpan> plain;
				for (size_t i = 0; i < lines.size(); ++i)
				{
					const auto click = clicks.find(samplesAt[i]);
					if (click != clicks.end() && click->second >= 1 && click->second <= 4)
						accented.at(static_cast<size_t>(click->second - 1)).push_back(lines[i]);
					else
						plain.push_back(lines[i]);
				}
				lines = std::move(plain);
			}
			const auto show = [](EventLanes& canvas, std::vector<TimeSpan> shownLines)
			{
				const std::vector<EventLanes::Lane>& shown = canvas.lanes();
				const bool same = !shown.empty() && shown[0].events.size() == shownLines.size() &&
					std::equal(shownLines.begin(), shownLines.end(), shown[0].events.begin(),
						[](const TimeSpan& a, const TimeSpan& b) { return a.start == b.start; });
				if (!same)
					canvas.setLanes({{g_gridLinesHeight, std::move(shownLines)}});
			};
			show(*m_gridLines, std::move(lines));
			for (size_t i = 0; i < accented.size(); ++i)
				show(*m_accentLines.at(i), std::move(accented.at(i)));
		}

		void EventDisplay::takeClickPatterns(const Json& metronome)
		{
			engine::metronome::MetronomeSettings settings;
			engine::metronome::apply(settings, metronome, false); // only its patterns count
			m_clickPatterns = engine::metronome::patternTable(settings.patterns);
		}

		void EventDisplay::setCuttingPositions(std::vector<int64_t> positions)
		{
			if (positions == m_cuttingPositions)
				return;
			m_cuttingPositions = std::move(positions);
			placeCuttingPositions();
		}

		void EventDisplay::placeCuttingPositions()
		{
			if (!alive())
				return;
			const double scale = m_view.scale > 0.0 ? m_view.scale : g_minScale;
			const auto seconds = [this](int64_t samples) { return static_cast<double>(samples) / m_time.sampleRate; };
			std::vector<double> lines;
			for (const int64_t position : m_cuttingPositions)
				if (const double x = (seconds(position) - m_view.start) / scale;
					x >= 0.0 && x <= width() && (lines.empty() || x - lines.back() >= g_cutDistance))
					lines.push_back(x);
			if (lines.size() != m_cutsShown)
			{
				std::string rml;
				for (size_t i = 0; i < lines.size(); ++i)
					rml += R"(<div class="cutting-position"/>)";
				m_cuts->SetInnerRML(rml);
				m_cutsShown = lines.size();
			}
			for (size_t i = 0; i < lines.size(); ++i)
				if (Rml::Element* line = m_cuts->GetChild(static_cast<int>(i)))
					line->SetProperty(Rml::PropertyId::Left, dp(lines[i]));
		}

		// The selected audio events' hitpoints (reference manual p. 636): a line with a handle at the top of the
		// event's lane at each hitpoint that counts, while the zoom is high enough for them to be g_hitpointDistance dp
		// apart.
		void EventDisplay::placeHitpoints()
		{
			if (!alive())
				return;
			const double scale = m_view.scale > 0.0 ? m_view.scale : g_minScale;
			std::string rml;
			std::vector<std::pair<double, size_t>> placed; // x in dp, lane
			for (const Shown& shown : m_events)
			{
				if (shown.hitpoints.empty() || !std::binary_search(m_selection.begin(), m_selection.end(), shown.id) ||
					shown.lane + 1 >= m_laneTops.size())
					continue;
				double last = std::numeric_limits<double>::lowest();
				for (const double at : shown.hitpoints)
				{
					const double x = (at - m_view.start) / scale;
					if (x < 0.0 || x > width() || x - last < g_hitpointDistance)
						continue;
					last = x;
					rml += R"(<div class="hitpoint"><div class="hitpoint-line"/><div class="hitpoint-handle"/></div>)";
					placed.emplace_back(x, shown.lane);
				}
			}
			if (rml != m_hitpointRows)
			{
				m_hitpointRows = rml;
				m_hitpoints->SetInnerRML(rml);
			}
			for (size_t i = 0; i < placed.size(); ++i)
				if (Rml::Element* marker = m_hitpoints->GetChild(static_cast<int>(i)))
				{
					const size_t lane = placed[i].second;
					marker->SetProperty(Rml::PropertyId::Left, dp(placed[i].first));
					marker->SetProperty(Rml::PropertyId::Top, dp(m_laneTops[lane] - m_view.top));
					marker->SetProperty(Rml::PropertyId::Height, dp(m_laneTops[lane + 1] - m_laneTops[lane]));
				}
		}

		double EventDisplay::ownHeight(uint64_t track) const
		{
			const auto height = m_heights.find(track);
			return height == m_heights.end() ? g_trackHeight : height->second;
		}

		double EventDisplay::trackHeight(uint64_t track) const
		{
			const double own = ownHeight(track);
			return m_inPlace.count(track) != 0 ? std::max(own, g_inPlaceHeight) : own;
		}

		void EventDisplay::setInPlaceTracks(std::set<uint64_t> tracks)
		{
			if (tracks == m_inPlace)
				return;
			m_inPlace = std::move(tracks);
			for (auto shown = m_inPlaceToolbars.begin(); shown != m_inPlaceToolbars.end();)
				shown = m_inPlace.count(*shown) == 0 ? m_inPlaceToolbars.erase(shown) : std::next(shown);
			setLanes();
			setView(m_view);
		}

		void EventDisplay::showInPlaceToolbar(uint64_t track, bool shown)
		{
			if (shown == inPlaceToolbarShown(track) || (shown && m_inPlace.count(track) == 0))
				return;
			if (shown)
				m_inPlaceToolbars.insert(track);
			else
				m_inPlaceToolbars.erase(track);
			if (m_layoutListener)
				m_layoutListener();
		}

		void EventDisplay::setTrackHeight(uint64_t track, double height)
		{
			m_heights[track] = std::clamp(height, g_minTrackHeight, g_maxTrackHeight);
			setLanes();
			setView(m_view);
		}

		void EventDisplay::setTrackHeights(const std::vector<uint64_t>& tracks, double height)
		{
			for (const uint64_t track : tracks)
				m_heights[track] = std::clamp(height, g_minTrackHeight, g_maxTrackHeight);
			setLanes();
			setView(m_view);
		}

		void EventDisplay::setOwnTrackHeights(std::map<uint64_t, double> heights)
		{
			for (auto& [track, height] : heights)
				height = std::clamp(height, g_minTrackHeight, g_maxTrackHeight);
			if (heights == m_heights)
				return;
			m_heights = std::move(heights);
			setLanes();
			setView(m_view);
		}

		void EventDisplay::setHiddenTracks(std::set<uint64_t> tracks)
		{
			if (tracks == m_hidden)
				return;
			m_hidden = std::move(tracks);
			showProject();
		}

		void EventDisplay::showLanes(uint64_t track, bool shown)
		{
			if (shown == lanesShown(track))
				return;
			if (shown)
				m_lanesShown.insert(track);
			else
				m_lanesShown.erase(track);
			showProject();
		}

		void EventDisplay::takeDisplayPreference(const std::string& key, const Json& value)
		{
			DisplayPreferences& display = m_display;
			if (key == "ui.showEventNames")
				display.names = value.get<bool>();
			else if (key == "ui.hideTruncatedEventNames")
				display.hideTruncated = value.get<bool>();
			else if (key == "ui.highlightSelectedEventBorders")
				display.highlightBorders = value.get<bool>();
			else if (key == "ui.eventOpacity")
				display.eventOpacity = value.get<int>();
			else if (key == "ui.smallestTrackHeightForData")
				display.dataHeight = value.get<int>();
			else if (key == "ui.smallestTrackHeightForName")
				display.nameHeight = value.get<int>();
			else if (key == "ui.waveformBrightness")
				display.waveformBrightness = value.get<int>();
			else if (key == "ui.appendClipName")
				display.appendClipName = value.get<bool>();
			else if (key == "ui.partDataMode")
				display.partDataMode = value.get<std::string>();
			else if (key == "ui.showControllers")
				display.controllers = value.get<bool>();
			else if (key == "ui.noteBrightness")
				display.noteBrightness = value.get<int>();
			else if (key == "ui.controllerBrightness")
				display.controllerBrightness = value.get<int>();
			else if (key == "editing.useDrumEditor")
				display.drums = value.get<bool>();
		}

		void EventDisplay::showDisplayPreferences()
		{
			if (!alive())
				return;
			// Highlight Borders of Selected Events: a state for the style sheets to show.
			m_root->SetClass("highlight-selected-borders", m_display.highlightBorders);
			// Event Opacity: the events' bodies, also selected and muted ones and folders' data blocks.
			for (EventLanes* lanes : {m_lanes, m_mutedLanes, m_selectedLanes, m_folderLanes})
				lanes->SetAttribute("body-opacity", m_display.eventOpacity / 100.0);
			for (EventNames* names : {m_names, m_mutedNames})
			{
				if (m_display.hideTruncated)
					names->SetAttribute("hide-truncated", true);
				else
					names->RemoveAttribute("hide-truncated");
			}
			for (PartContents* contents : {m_contents, m_mutedContents})
			{
				contents->SetAttribute("brightness", m_display.noteBrightness / 100.0);
				contents->SetAttribute("controller-brightness", m_display.controllerBrightness / 100.0);
			}
			m_contentsHeights.clear();
			if (m_namesAppended != m_display.appendClipName)
				showProject(); // the names it read
			setLanes();
			apply();
		}

		void EventDisplay::showNamesAndContents(const std::vector<EventLanes::Lane>& lanes)
		{
			std::vector<float> heights;
			heights.reserve(lanes.size());
			for (const EventLanes::Lane& lane : lanes)
				heights.push_back(lane.height);
			const bool moving = m_drag == Drag::Events && m_dragMoved;
			const bool repeating = m_drag == Drag::Repeat && m_repeatCount > 0;
			const TimeSpan repeated = repeating ? selectionBlock().value_or(TimeSpan{}) : TimeSpan{};
			const int64_t repeatTicks = repeating && repeated.length > 0.0
				? m_time.tempo.toTicks(repeated.start + repeated.length) - m_time.tempo.toTicks(repeated.start)
				: 0;
			const bool preview = moving || repeating;
			// A drag sets the lanes again on every move: the names and contents stay as they are while the lanes do,
			// unless the drag moves the selected events, whose names and notes follow the overlay.
			if (!preview && !heights.empty() && heights == m_contentsHeights)
				return;
			m_contentsHeights = preview ? std::vector<float>{} : heights;
			std::vector<EventNames::Lane> names(lanes.size());
			std::vector<EventNames::Lane> mutedNames(lanes.size());
			std::vector<PartContents::Lane> contents(lanes.size());
			std::vector<PartContents::Lane> mutedContents(lanes.size());
			for (size_t i = 0; i < lanes.size(); ++i)
			{
				names[i].height = mutedNames[i].height = lanes[i].height;
				contents[i].height = mutedContents[i].height = lanes[i].height;
			}
			const bool data = m_display.partDataMode != "off";
			const double shift = moving ? m_dragDx * m_view.scale : 0.0;
			const bool shiftedTicks = moving && m_dragTicks.has_value();
			const int64_t ticks = shiftedTicks ? *m_dragTicks : 0;
			const int laneShift = moving ? m_dragLanes : 0;
			const auto movedTime = [this, shiftedTicks, ticks, shift](double time)
			{ return shiftedTicks ? m_time.tempo.toSeconds(m_time.tempo.toTicks(time) + ticks) : time + shift; };
			const auto selected = [this](uint64_t id)
			{ return id != 0 && std::binary_search(m_selection.begin(), m_selection.end(), id); };
			std::map<uint64_t, bool> audio;
			for (const Shown& shown : m_events)
				audio.emplace(shown.id, shown.audio);
			const auto namesAt = [this, &lanes](size_t lane)
			{
				return m_display.names && lane < lanes.size() &&
					lanes[lane].height >= static_cast<float>(m_display.nameHeight);
			};
			const auto partsAt = [this, &lanes](size_t lane)
			{ return lane < lanes.size() && lanes[lane].height >= static_cast<float>(m_display.dataHeight); };
			const auto addName = [&](size_t lane, const EventNames::Name& name)
			{
				if (!namesAt(lane))
					return;
				(name.muted ? mutedNames : names)[lane].names.push_back(name);
			};
			for (size_t lane = 0; lane < m_trackNames.size() && lane < lanes.size(); ++lane)
				for (const EventNames::Name& name : m_trackNames[lane].names)
				{
					if (moving && selected(name.id))
					{
						const int64_t target = static_cast<int64_t>(lane) + laneShift;
						if (target < 0 || target >= static_cast<int64_t>(lanes.size()))
							continue;
						EventNames::Name moved = name;
						moved.start = movedTime(name.start);
						const auto isAudio = audio.find(name.id);
						if (shiftedTicks && (isAudio == audio.end() || !isAudio->second))
							moved.length = movedTime(name.end()) - moved.start;
						addName(static_cast<size_t>(target), moved);
						continue;
					}
					addName(lane, name);
					if (repeating && selected(name.id))
						for (int copy = 1; copy <= m_repeatCount; ++copy)
						{
							EventNames::Name copyName = name;
							copyName.start = name.start + (copy * repeated.length);
							addName(lane, copyName);
						}
				}
			const auto addPart = [&](size_t lane, PartContents::Part part)
			{
				if (!partsAt(lane))
					return;
				const bool drums = part.drums && m_display.drums;
				if (!drums && !data)
					return;
				part.drums = drums;
				part.scores = !drums && m_display.partDataMode == "scores";
				if (!m_display.controllers)
					part.controllers.clear();
				(part.muted ? mutedContents : contents)[lane].parts.push_back(std::move(part));
			};
			for (size_t lane = 0; lane < m_trackContents.size() && lane < lanes.size(); ++lane)
				for (const PartContents::Part& held : m_trackContents[lane].parts)
				{
					if (moving && selected(held.id))
					{
						if (laneShift != 0 && m_laneAutomation[lane] != 0)
							continue; // leaves the track whose data the automation track shows
						const int64_t target = static_cast<int64_t>(lane) + laneShift;
						if (target < 0 || target >= static_cast<int64_t>(lanes.size()))
							continue;
						PartContents::Part part = held;
						part.start = movedTime(held.start);
						part.length = movedTime(held.end()) - part.start;
						for (PartContents::Note& note : part.notes)
						{
							const double end = movedTime(note.start + note.length);
							note.start = movedTime(note.start);
							note.length = end - note.start;
							note.ticks = shiftedTicks ? note.ticks + ticks : m_time.tempo.toTicks(note.start);
						}
						for (PartContents::Controller& controller : part.controllers)
							controller.position = movedTime(controller.position);
						addPart(static_cast<size_t>(target), std::move(part));
						continue;
					}
					addPart(lane, held);
					if (repeating && selected(held.id))
						for (int copy = 1; copy <= m_repeatCount; ++copy)
						{
							PartContents::Part part = held;
							const double delta = copy * repeated.length;
							part.start = held.start + delta;
							for (PartContents::Note& note : part.notes)
							{
								note.start += delta;
								note.ticks += copy * repeatTicks;
							}
							for (PartContents::Controller& controller : part.controllers)
								controller.position += delta;
							addPart(lane, std::move(part));
						}
				}
			for (std::vector<EventNames::Lane>* list : {&names, &mutedNames})
				for (EventNames::Lane& lane : *list)
					std::stable_sort(lane.names.begin(), lane.names.end(),
						[](const EventNames::Name& a, const EventNames::Name& b) { return a.start < b.start; });
			for (std::vector<PartContents::Lane>* list : {&contents, &mutedContents})
				for (PartContents::Lane& lane : *list)
					std::stable_sort(lane.parts.begin(), lane.parts.end(),
						[](const PartContents::Part& a, const PartContents::Part& b) { return a.start < b.start; });
			m_names->setLanes(std::move(names));
			m_mutedNames->setLanes(std::move(mutedNames));
			m_contents->setLanes(std::move(contents));
			m_mutedContents->setLanes(std::move(mutedContents));
		}

		void EventDisplay::setFolderMode(const std::string& mode)
		{
			if (mode == m_folderMode)
				return;
			m_folderMode = mode;
			showProject();
		}

		void EventDisplay::setTreatMutedAudioLikeDeleted(bool on)
		{
			if (on == m_treatMutedAudioLikeDeleted)
				return;
			m_treatMutedAudioLikeDeleted = on;
			showProject();
		}

		void EventDisplay::setAutoScroll(bool on)
		{
			m_autoScroll.setOn(on);
			m_suspended = false;
			follow();
			showAutoScroll();
		}

		void EventDisplay::setAutoScrollMode(AutoScrollMode mode)
		{
			m_autoScroll.setMode(mode);
			follow();
			showAutoScroll();
		}

		void EventDisplay::setSuspendAutoScrollWhenEditing(bool suspend)
		{
			m_autoScroll.setSuspendWhenEditing(suspend);
			showAutoScroll();
		}

		// The snap grid follows the format at once; the engine's snap.changed confirms it.
		void EventDisplay::setRulerFormat(TimeFormat format)
		{
			m_format = format;
			const std::string name = timeFormatName(format);
			if (const std::optional<engine::GridFormat> grid = engine::gridFormatFromName(name);
				grid && *grid != m_snap.format)
			{
				m_snap.format = *grid;
				setSnap({{"format", name}});
			}
			showRuler();
		}

		// Settings the engine sent before it had the format the ruler chose keep that format.
		void EventDisplay::takeSnap(const Json& settings)
		{
			const engine::GridFormat chosen = m_snap.format;
			m_snap = engine::snapSettingsFrom(settings, m_snap);
			if (m_formatsSent > 0)
				m_snap.format = chosen;
			followSnapFormat();
		}

		void EventDisplay::followSnapFormat()
		{
			if (const std::optional<TimeFormat> format = timeFormatFromName(engine::gridFormatName(m_snap.format));
				format && *format != m_format)
			{
				m_format = *format;
				showRuler();
			}
		}

		void EventDisplay::showRuler()
		{
			if (!alive())
				return;
			m_ruler->setScale(rulerScale(m_format, m_time));
			m_ruler->SetAttribute("format", timeFormatName(m_format));
			showFormat();
			showSnap(); // the grid types are the format's
		}

		void EventDisplay::requestPresets()
		{
			m_binding.send("settings.get", {{"key", "ui.zoomPresets"}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || !result.ok())
						return;
					m_presets = result.value.at("value");
					m_presetsKnown = true;
					showPresets();
				});
		}

		void EventDisplay::followUserFrames(int framesPerSecond)
		{
			const int rate = std::max(1, framesPerSecond);
			m_userFramesKnown = true;
			if (rate == m_time.userFramesPerSecond)
				return;
			m_time.userFramesPerSecond = rate;
			showRuler();
			showGrid();
			for (const std::function<void()>& listener : m_viewListeners)
				listener();
		}

		void EventDisplay::setCrossHair(bool shown)
		{
			m_crossHair = shown;
			showTools(); // and only with the tools that use it
		}

		void EventDisplay::addZoomPreset(const std::string& name)
		{
			const double seconds = visibleLength();
			Json presets = Json::array();
			for (const Json& preset : m_presets)
				if (preset.at("name") != name)
					presets.push_back(preset);
			presets.push_back({{"name", name}, {"seconds", seconds}});
			m_presets = std::move(presets);
			m_presetsKnown = true;
			m_binding.send("zoom.savePreset", {{"name", name}, {"seconds", seconds}});
			showPresets();
		}

		bool EventDisplay::applyZoomPreset(const std::string& name)
		{
			const auto preset = std::find_if(
				m_presets.begin(), m_presets.end(), [&name](const Json& each) { return each.at("name") == name; });
			if (preset == m_presets.end())
				return false;
			zoomTo(m_view.start, m_view.start + preset->at("seconds").get<double>());
			return true;
		}

		void EventDisplay::removeZoomPreset(const std::string& name)
		{
			Json presets = Json::array();
			for (const Json& preset : m_presets)
				if (preset.at("name") != name)
					presets.push_back(preset);
			m_presets = std::move(presets);
			m_presetsKnown = true;
			m_binding.send("zoom.removePreset", {{"name", name}});
			showPresets();
		}

		void EventDisplay::renameZoomPreset(const std::string& from, const std::string& to)
		{
			for (Json& preset : m_presets)
				if (preset.at("name") == from)
					preset["name"] = to;
			m_presetsKnown = true;
			m_binding.send("zoom.renamePreset", {{"name", from}, {"newName", to}});
			showPresets();
		}

		// Every listener the display has on its root and document: off them in the destructor, and off the old
		// ones in clearElements, while they still exist — an element calls OnDetach on its listeners when it goes,
		// and the display may go before the old document does (AppUi destroys it before the shell's contexts).
		void EventDisplay::removeListeners()
		{
			if (m_root)
				for (const Rml::EventId id : g_rootEvents)
					m_root->RemoveEventListener(id, this);
			if (m_document != nullptr)
			{
				m_document->RemoveEventListener(g_fileDropEvent, this);
				for (const Rml::EventId id : g_documentEvents)
					m_document->RemoveEventListener(id, this);
				m_document->RemoveEventListener(m_reloadEvent, this);
			}
			// The floating toolbars' windows while their documents are still there (#1322).
			for (const ToolbarControls& controls : m_toolbars)
				if (Rml::Element* document = controls.document.get(); document != nullptr && document != m_document)
					for (const Rml::EventId id : g_toolbarEvents)
						document->RemoveEventListener(id, this);
		}

		void EventDisplay::clearElements()
		{
			// The old root and document are still there while the reload event is handled: every listener comes off
			// them now, so that neither calls into the display after this, and the destructor's early return through
			// !alive() is safe.
			removeListeners();
			m_root.reset();
			m_document = nullptr;
			m_overview = m_overviewView = m_area = m_rangeElement = m_rectangle = nullptr;
			m_overviewEvents = m_lanes = m_gridLines = m_snapPoints = nullptr;
			m_accentLines = {};
			m_ruler = nullptr;
			m_waveforms.reset();
			m_contents = nullptr;
			m_names = nullptr;
			m_mutedLanes = m_selectedLanes = m_folderLanes = nullptr;
			m_fadeLines = nullptr;
			m_partMarks = m_cuts = m_hitpoints = m_volumeReadout = m_dragInfo = nullptr;
			m_automationArea = m_editor = m_scaleHandle = m_curveEditor = nullptr;
			m_crossVertical = m_crossHorizontal = m_cursorLine = m_stepCursor = nullptr;
			m_punchHandles = {};
			m_locatorRange = m_locatorArea = nullptr;
			m_locatorHandles = {};
			m_toolbars.clear(); // the project window's toolbar goes with its document
			m_toolbox = m_contextMenu = m_notification = m_refusal = nullptr;
			m_alive.reset(); // the binding's answers that arrive later find it expired
		}

		void EventDisplay::ProcessEvent(Rml::Event & event)
		{
			if (!alive())
				return;
			const Rml::ElementDocument* document = event.GetCurrentElement()->GetOwnerDocument();
			if (document != m_document)
			{
				// A floating toolbar's window (#1322): the display's controls are the ones the toolbar there has, and
				// its clicks and changes come to the display as the project window's do.
				if (document != nullptr && controlsOf(*document) != nullptr)
				{
					Rml::Element* control = event.GetTargetElement();
					if (event.GetId() == Rml::EventId::Click)
						click(control,
							event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0);
					else if (event.GetId() == Rml::EventId::Change)
						toolbarChanged(control, event.GetParameter<bool>("value", false));
					return;
				}
				dialogEvent(event);
				return;
			}
			if (event.GetType() == g_fileDropEvent)
			{
				dropFiles(event);
				return;
			}
			if (event.GetType() == m_reloadEvent)
			{
				// The document this display filled is loaded again and the old one closed: its elements are freed, so
				// the display keeps no pointers to them, and its binding answers stop.
				clearElements();
				return;
			}
			Rml::Element* target = event.GetTargetElement();
			switch (event.GetId())
			{
			case Rml::EventId::Mousedown:
				if (inInPlaceEditor(target))
					break; // the editor's (ui/inplaceeditor.h)
				if (target != nullptr && target->Closest(".arranger-lane-event") != nullptr)
					break; // the arranger track's lane's (ui/transposetrack.h), which lets it propagate for RmlUi's
						   // drag
				runWaitingActions();
				if (!alive())
					break;
				if (target != nullptr && event.GetParameter<int>("button", 0) == 0)
					mouseDown(event, *target);
				else if (event.GetParameter<int>("button", 0) == 1 && inside(target, m_area))
					areaRightDown(event, dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F)),
						(event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio());
				break;
			case Rml::EventId::Mousemove:
			case Rml::EventId::Mouseover: // back over the lanes, e.g. when a menu over them closes, without a move
				if (event.GetId() == Rml::EventId::Mousemove && event.GetCurrentElement() == m_document)
				{
					mouseMove(event);
				}
				else if (event.GetId() == Rml::EventId::Mousemove ? inside(target, m_area) : target == m_area)
				{
					// The cross-hair cursor; the style sheets show it while the mouse is over the event lanes.
					const double x = dpFrom(*m_area, event.GetParameter<float>("mouse_x", 0.0F));
					const double y =
						(event.GetParameter<float>("mouse_y", 0.0F) - m_area->GetAbsoluteTop()) / dpRatio();
					m_crossVertical->SetProperty(Rml::PropertyId::Left, dp(x));
					m_crossHorizontal->SetProperty(Rml::PropertyId::Top, dp(y));
					if (inInPlaceEditor(target))
					{
						// The in-place editor's own tool chooses its pointers, the OS's arrow where it sets none
						// (#2171).
						m_mouse.reset();
						if (m_drag == Drag::None)
							setPointer(*m_area, "");
						showAutomationHandle();
						break;
					}
					// The mouse pointer for what a press there does, with the modifier keys held. A mouseover carries
					// no key state (RmlUi sends it without modifiers when a menu over the lanes closes), so the held
					// keys are updated on mouse moves and key events only.
					m_mouse = std::make_pair(dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F)),
						(event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio());
					if (event.GetId() == Rml::EventId::Mousemove)
						heldKeys(event);
					showPointer();
				}
				break;
			case Rml::EventId::Mouseout:
				// Left the event lanes: their changes don't change the pointer until the mouse is back.
				if (target == m_area)
				{
					m_mouse.reset();
					showAutomationHandle();
				}
				break;
			case Rml::EventId::Keydown:
				// Escape cancels a drag of edges (#732), a move of events (#799) or a drag on an automation track
				// (#2876), and does nothing else then.
				if (event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE &&
					(cancelResize() || cancelMove() || cancelAutomation()))
				{
					event.StopPropagation();
					break;
				}
				heldKeys(event); // a modifier key may change what a press does
				resizeKeysChanged();
				break;
			case Rml::EventId::Keyup:
				heldKeys(event);
				resizeKeysChanged();
				break;
			case Rml::EventId::Mouseup:
				locatorUp();
				areaUp(event);
				m_drag = Drag::None;
				showPointer();
				showAutomationHandle(); // also with the mouse outside the lanes, where showPointer does nothing
				break;
			case Rml::EventId::Dblclick:
				doubleClick(event);
				break;
			case Rml::EventId::Mousescroll:
				wheel(event);
				break;
			case Rml::EventId::Resize:
				setView(m_view);
				break;
			case Rml::EventId::Dragdrop:
				// The sampler panel's Drag MIDI Phrase to Project (reference manual p. 720): the slices' part where it
				// is dropped.
				if (const auto* dragged =
						static_cast<const Rml::Element*>(event.GetParameter<void*>("drag_element", nullptr));
					dragged != nullptr && dragged->HasAttribute("phrase"))
					dropPhrase(static_cast<uint64_t>(dragged->GetAttribute<int64_t>("phrase", 0)),
						event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F));
				break;
			case Rml::EventId::Dragend:
				dragEndedOutside(event);
				break;
			case Rml::EventId::Click:
				click(
					target, event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0);
				break;
			case Rml::EventId::Change:
				toolbarChanged(target, event.GetParameter<bool>("value", false));
				break;
			default:
				break;
			}
		}

		void EventDisplay::mouseDown(Rml::Event & event, Rml::Element & target)
		{
			// A drag whose release the display didn't see (#732): of events' edges, or of a range's contents or edges,
			// which puts the range back.
			if (!m_resizeWanted.is_null())
			{
				endResize();
				showProject();
			}
			if (m_drag == Drag::RangeMove || m_drag == Drag::RangeEdge)
				setRange(m_dragRange);
			const auto x = event.GetParameter<float>("mouse_x", 0.0F);
			const auto y = event.GetParameter<float>("mouse_y", 0.0F);
			m_dragX = x;
			m_dragY = y;
			m_dragView = m_view;
			m_dragZoomed = false;
			if (&target == m_punchHandles[0] || &target == m_punchHandles[1])
			{
				const bool in = &target == m_punchHandles[0];
				m_drag = in ? Drag::PunchIn : Drag::PunchOut;
				m_dragTime = static_cast<double>(m_punch.at(in ? 0 : 1)) / m_time.sampleRate;
			}
			else if (inside(&target, m_ruler) && y < m_ruler->GetAbsoluteTop() + (m_ruler->GetClientHeight() / 2.0F))
			{
				locatorDown(event, target);
				return; // goes on, so that RmlUi's drag starts, whose dragend comes outside the window too
			}
			else if (inside(&target, m_ruler))
			{
				// The lower half moves the project cursor there, and zooms when dragged down or up.
				m_dragAt = dpFrom(*m_ruler, x);
				m_dragTime = m_view.start + (m_dragAt * m_view.scale);
				m_drag = Drag::Ruler;
				m_binding.send("transport.locate", {{"position", positionSamples(m_dragTime, m_time.sampleRate)}});
			}
			else if (inside(&target, m_overview))
			{
				m_dragLength = overviewLength();
				const double across = m_overview->GetClientWidth() / dpRatio();
				const double at = dpFrom(*m_overview, x);
				const double left = m_view.start / m_dragLength * across;
				const double right = (m_view.start + visibleLength()) / m_dragLength * across;
				if (std::abs(at - right) <= g_overviewEdge)
				{
					m_drag = Drag::OverviewEnd;
				}
				else if (std::abs(at - left) <= g_overviewEdge)
				{
					m_drag = Drag::OverviewStart;
				}
				else
				{
					if (at < left || at > right)
					{
						scrollTo((at / across * m_dragLength) - (visibleLength() / 2.0)); // centres the view there
						m_dragView = m_view;
					}
					m_drag = Drag::OverviewMove;
				}
			}
			else if (inside(&target, m_area))
			{
				if (m_playing && m_autoScroll.on() && m_autoScroll.suspendWhenEditing())
				{
					m_suspended = true;
					showAutoScroll();
				}
				areaDown(event, dpFrom(*m_lanes, x), (y - m_lanes->GetAbsoluteTop()) / dpRatio());
				return; // goes on, so that RmlUi sends double clicks
			}
			event.StopPropagation();
		}

		void EventDisplay::locatorDown(Rml::Event & event, const Rml::Element& target)
		{
			m_drag = Drag::None;
			m_dragMoved = false;
			m_dragTime = std::max(m_view.start + (dpFrom(*m_ruler, m_dragX) * m_view.scale), 0.0);
			const bool left =
				event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0;
			const bool right = event.GetParameter<int>("alt_key", 0) != 0;
			if (left || right)
			{
				const int64_t to = positionSamples(snapped(m_dragTime), m_time.sampleRate);
				Json locators = Json::object();
				if (left)
					locators["left"] = to;
				if (right)
					locators["right"] = to;
				m_binding.send("transport.set", std::move(locators));
				return;
			}
			m_pressLocators = m_wantedLocators = {m_left, m_right};
			if (&target == m_locatorHandles[0] || &target == m_locatorHandles[1])
			{
				const bool isLeft = &target == m_locatorHandles[0];
				m_drag = isLeft ? Drag::LocatorLeft : Drag::LocatorRight;
				m_dragTime = static_cast<double>(isLeft ? m_left : m_right) / m_time.sampleRate;
				return;
			}
			const int64_t at = positionSamples(m_dragTime, m_time.sampleRate);
			m_drag = at >= std::min(m_left, m_right) && at < std::max(m_left, m_right) ? Drag::LocatorMove
																					   : Drag::LocatorRange;
		}

		void EventDisplay::locatorMove(double dx)
		{
			if (!m_dragMoved && std::abs(dx) < g_locatorDragStart)
				return;
			m_dragMoved = true;
			const auto snappedSamples = [this](double seconds, std::optional<double> from)
			{ return positionSamples(std::max(0.0, snapped(seconds, from)), m_time.sampleRate); };
			const double moved = dx * m_view.scale;
			std::array<int64_t, 2> to = m_pressLocators;
			if (m_drag == Drag::LocatorLeft)
			{
				to[0] = snappedSamples(m_dragTime + moved, m_dragTime);
			}
			else if (m_drag == Drag::LocatorRight)
			{
				to[1] = snappedSamples(m_dragTime + moved, m_dragTime);
			}
			else if (m_drag == Drag::LocatorRange)
			{
				const int64_t from = snappedSamples(m_dragTime, std::nullopt);
				const int64_t end = snappedSamples(m_dragTime + moved, std::nullopt);
				if (from == end) // no range yet
					return;
				to = {std::min(from, end), std::max(from, end)};
			}
			else
			{
				// The range keeps its length; its earlier end snaps.
				const int64_t first = std::min(to[0], to[1]);
				const double from = static_cast<double>(first) / m_time.sampleRate;
				const int64_t shift = std::min(snappedSamples(from + moved, from) - first,
					static_cast<int64_t>(time::g_maxPosition) - std::max(to[0], to[1]));
				to[0] += shift;
				to[1] += shift;
			}
			if (to == std::exchange(m_wantedLocators, to))
				return;
			Json locators = Json::object();
			if (m_drag != Drag::LocatorRight)
				locators["left"] = to[0];
			if (m_drag != Drag::LocatorLeft)
				locators["right"] = to[1];
			m_binding.send("transport.set", std::move(locators));
		}

		void EventDisplay::locatorUp()
		{
			if (m_drag != Drag::LocatorLeft && m_drag != Drag::LocatorRight && m_drag != Drag::LocatorRange &&
				m_drag != Drag::LocatorMove)
				return;
			if (std::exchange(m_drag, Drag::None) == Drag::LocatorMove && !m_dragMoved)
				m_binding.send("transport.set", {{"cycle", !m_cycle}});
			m_dragMoved = false;
		}

		void EventDisplay::mouseMove(Rml::Event & event)
		{
			if (m_drag == Drag::None)
				return;
			const double dx = (event.GetParameter<float>("mouse_x", 0.0F) - m_dragX) / dpRatio();
			const double dy = (event.GetParameter<float>("mouse_y", 0.0F) - m_dragY) / dpRatio();
			const double across = m_overview->GetClientWidth() / dpRatio();
			const double seconds = across > 0.0 ? dx / across * m_dragLength : 0.0;
			const auto zoomed = [this]
			{
				// One step in the zoom history for the whole drag.
				if (!std::exchange(m_dragZoomed, true))
				{
					m_undo.push_back(m_dragView);
					m_redo.clear();
				}
			};
			TimelineView view = m_dragView;
			switch (m_drag)
			{
			case Drag::Ruler:
				if (dy == 0.0 && !m_dragZoomed)
					return;
				zoomed();
				view.scale =
					std::clamp(m_dragView.scale * std::pow(2.0, -dy / g_dragZoomDistance), g_minScale, g_maxScale);
				view.start = m_dragTime - (m_dragAt * view.scale);
				break;
			case Drag::PunchIn:
			case Drag::PunchOut:
			{
				const double to = std::max(0.0, snapped(m_dragTime + (dx * m_view.scale), m_dragTime));
				m_binding.send("transport.set",
					{{m_drag == Drag::PunchIn ? "punchInPosition" : "punchOutPosition",
						positionSamples(to, m_time.sampleRate)}});
				return;
			}
			case Drag::LocatorLeft:
			case Drag::LocatorRight:
			case Drag::LocatorRange:
			case Drag::LocatorMove:
				locatorMove(dx);
				return;
			case Drag::OverviewMove:
				view.start += seconds;
				break;
			case Drag::OverviewStart:
			case Drag::OverviewEnd:
			{
				if (!(width() > 0.0))
					return;
				zoomed();
				double start = m_dragView.start;
				double end = m_dragView.start + (width() * m_dragView.scale);
				(m_drag == Drag::OverviewStart ? start : end) += seconds;
				view.start = std::min(start, end - (width() * g_minScale));
				view.scale = std::clamp((end - view.start) / width(), g_minScale, g_maxScale);
				break;
			}
			case Drag::Events:
			case Drag::ResizeStart:
			case Drag::ResizeEnd:
			case Drag::Slip:
			case Drag::Rectangle:
			case Drag::Range:
			case Drag::RangeMove:
			case Drag::RangeEdge:
			case Drag::RangeVolume:
			case Drag::DrawPart:
			case Drag::Comp:
			case Drag::Play:
			case Drag::Click:
			case Drag::FadeIn:
			case Drag::FadeOut:
			case Drag::Crossfade:
			case Drag::Automation:
			case Drag::Volume:
			case Drag::VolumePoint:
			case Drag::CurveEditor:
			case Drag::TimeWarp:
			case Drag::Repeat:
				areaMove(event, dx, dy);
				return;
			case Drag::None:
				return;
			}
			setView(view);
		}

		void EventDisplay::wheel(Rml::Event & event)
		{
			const float lines = wheelLines(event);
			const auto across = event.GetParameter<float>("wheel_delta_x", 0.0F);
			const bool control =
				event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0;
			const bool shift = event.GetParameter<int>("shift_key", 0) != 0;
			if (!control && m_wheelVolume && inside(event.GetTargetElement(), m_area) &&
				wheelVolume(dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F)),
					(event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio(), lines, shift))
			{
				event.StopPropagation();
				return;
			}
			if (control && shift)
			{
				remember();
				zoomVertically(std::pow(g_wheelZoomStep, -lines));
			}
			else if (control)
			{
				// Around the time under the mouse.
				remember();
				const double x = dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F));
				zoomAround(std::pow(g_wheelZoomStep, lines), m_view.start + (x * m_view.scale), x);
			}
			else if (shift)
			{
				scrollTo(m_view.start + (lines * g_wheelScroll * visibleLength()));
			}
			else
			{
				TimelineView view = m_view;
				view.start += across * g_wheelScroll * visibleLength();
				view.top += lines * g_trackHeight;
				setView(view);
			}
			event.StopPropagation();
		}
	}
