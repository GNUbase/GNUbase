// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pannerview.h"

#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/rmlui.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		constexpr double g_fine = 0.1; // Shift scales the drag to this share of it (p. 823)
		constexpr std::array<engine::ObjectZone, 4> g_zones = {
			engine::ObjectZone::Front, engine::ObjectZone::Rear, engine::ObjectZone::Left, engine::ObjectZone::Right};

		constexpr std::array<Rml::EventId, 6> g_events = {Rml::EventId::Mousedown, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Mouseup, Rml::EventId::Dblclick, Rml::EventId::Mousemove};

		// What the panner's window hears: its buttons, its knobs' and views' changes, the mouse coming onto and off
		// the Field Size knob, and the buttons of its drag.
		constexpr std::array<Rml::EventId, 7> g_panelEvents = {Rml::EventId::Click, Rml::EventId::Change,
			Rml::EventId::Mouseover, Rml::EventId::Mouseout, Rml::EventId::Mousedown, Rml::EventId::Mouseup,
			Rml::EventId::Dragend};

		bool rearView(const Rml::Element& element)
		{
			return element.GetAttribute<Rml::String>("view", "top") == "rear";
		}

		bool overview(const Rml::Element& element)
		{
			return element.HasAttribute("overview");
		}

		bool ambisonics(const engine::ChannelFormat& destination)
		{
			return engine::ambisonicsOrder(destination) > 0;
		}

		bool hasTopSpeakers(const engine::ChannelFormat& destination)
		{
			const std::vector<engine::Speaker>& layout = engine::speakers(destination);
			return std::any_of(layout.begin(), layout.end(),
				[](engine::Speaker speaker) { return engine::speakerPosition(speaker).z > 0.0; });
		}

		bool hasLfe(const engine::ChannelFormat& destination)
		{
			const std::vector<engine::Speaker>& layout = engine::speakers(destination);
			return std::find(layout.begin(), layout.end(), engine::Speaker::Lfe) != layout.end();
		}

		bool miniature(const Rml::Element& element)
		{
			return !element.IsClassSet("panner-view");
		}

		// p. 821 has the speaker buttons only in the inspector's miniature and the panner's window, not in the mixers'
		// miniatures, whose strips are too narrow to give them room around the room.
		bool showsSpeakers(const Rml::Element& element)
		{
			return !element.IsClassSet("mixer-panner-view") && !element.IsClassSet("send-panner-view");
		}

		// Whether the mouse is on the Field Size knob, which shows the distance in the views (p. 857), or in it.
		bool overFieldSize(const Rml::Element& element, const Rml::Element& root)
		{
			for (const Rml::Element* at = &element; at != nullptr && at != &root; at = at->GetParentNode())
				if (at->GetId() == "panner-fieldSize")
					return true;
			return false;
		}

		// On a speaker destination everything below ear level is the floor; only Ambisonics uses negative heights.
		double effectiveHeight(double height, engine::ChannelFormat destination)
		{
			return ambisonics(destination) ? height : std::clamp(height, 0.0, 1.0);
		}

		Curve* appendCurve(Rml::Element& parent, const char* classes)
		{
			Rml::XMLAttributes attributes;
			attributes["start"] = 0;
			attributes["end"] = 1;
			attributes["class"] = classes;
			return dynamic_cast<Curve*>(
				parent.AppendChild(Rml::Factory::InstanceElement(&parent, "curve", "curve", attributes)));
		}

		// The room's two axes this view shows, as -1 to 1 across and up: x and y (front) from the top, x and height
		// from the rear. For a speaker format the rear view puts the floor (height 0) at the bottom and the top
		// speakers (height 1) at the top; Ambisonics uses the height range -1 to 1.
		std::pair<double, double> viewAxes(
			const Rml::Element& element, const engine::RoomPosition& at, engine::ChannelFormat destination)
		{
			if (!rearView(element))
				return {at.x, at.y};
			if (ambisonics(destination))
				return {at.x, at.z};
			return {at.x, (2.0 * effectiveHeight(at.z, destination)) - 1.0};
		}

		double heightOf(const Rml::Element& element, double up, engine::ChannelFormat destination)
		{
			if (!rearView(element) || ambisonics(destination))
				return up;
			return std::clamp((up + 1.0) / 2.0, 0.0, 1.0);
		}

		CurvePoint curvePoint(const Rml::Vector2<double>& at, bool terminator = false)
		{
			return {at.x, 1.0 - at.y, engine::AutomationShape::Linear, 0.0, false, terminator};
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		void setText(Rml::Element& element, const std::string& text)
		{
			if (element.GetInnerRML() != Rml::StringUtilities::EncodeRml(text))
				widgets::showText(element, text);
		}

		void setFlag(Rml::Element& element, const char* name, bool on)
		{
			if (on == element.HasAttribute(name))
				return;
			if (on)
				element.SetAttribute(name, "");
			else
				element.RemoveAttribute(name);
		}

		double normalizedDegrees(double degrees)
		{
			degrees = std::fmod(degrees + 180.0, 360.0);
			if (degrees < 0.0)
				degrees += 360.0;
			return degrees - 180.0;
		}

		// The panner's setting with a channel.set surround key, or null for the decoder's and unknown keys. The
		// panner's are the first g_pannerFieldCount of g_surroundFields, the Field Size the last of them (p. 857).
		const engine::SurroundField* pannerField(const std::string& key)
		{
			for (size_t i = 0; i < engine::g_pannerFieldCount; ++i)
				if (key == engine::g_surroundFields[i].key)
					return &engine::g_surroundFields[i];
			return nullptr;
		}
	}

	bool objectSourceChannel(const engine::Json& project, uint64_t channel)
	{
		if (channel == 0)
			return false;
		const auto adm = project.find("adm");
		if (adm == project.end() || !adm->is_object())
			return false;
		const auto objects = adm->find("objects");
		if (objects == adm->end() || !objects->is_array() || objects->empty())
			return false;
		uint64_t trackId = 0;
		if (const auto tracks = project.find("tracks"); tracks != project.end() && tracks->is_array())
			for (const Json& track : *tracks)
				if (track.value("channel", uint64_t{0}) == channel)
				{
					trackId = track.value("id", uint64_t{0});
					break;
				}
		if (trackId == 0)
			return false;
		return std::any_of(objects->begin(), objects->end(), [trackId](const Json& object)
			{ return !object.value("bed", false) && object.value("track", uint64_t{0}) == trackId; });
	}

	engine::SpeakerStates speakerStatesOf(const engine::Json& channel)
	{
		engine::SpeakerStates states;
		const engine::Json given = channel.value("speakerStates", engine::Json::object());
		for (const auto& [name, state] : given.items())
		{
			const std::optional<engine::Speaker> speaker = engine::speakerFromName(name);
			if (speaker.has_value() && state.is_object())
			{
				uint8_t& flags = states.at(*speaker);
				if (state.value("solo", false))
					flags |= engine::SpeakerStates::Solo;
				if (state.value("mute", false))
					flags |= engine::SpeakerStates::Mute;
				if (state.value("disabled", false))
					flags |= engine::SpeakerStates::Disabled;
			}
		}
		return states;
	}

	const engine::Json* sendOf(const engine::Json& channel, const PannerSource& source)
	{
		const int number = source.send != 0 ? source.send : source.cue;
		const auto sends = channel.find(source.send != 0 ? "sends" : "cueSends");
		if (number < 1 || sends == channel.end() || static_cast<size_t>(number) > sends->size())
			return nullptr;
		return &sends->at(static_cast<size_t>(number) - 1);
	}

	std::optional<engine::ChannelFormat> sendFormatOf(
		const engine::Json& project, const engine::Json& channel, const PannerSource& source)
	{
		if (source.send != 0)
		{
			const Json* send = sendOf(channel, source);
			return send != nullptr ? destinationFormatOf(project, {{"output", send->at("destination")}}) : std::nullopt;
		}
		if (const auto cues = project.find("cueMixes"); cues != project.end())
			for (const Json& cue : *cues)
				if (cue.at("slot") == source.cue)
					return engine::formatFromName(cue.at("format").get<std::string>());
		return std::nullopt;
	}

	PannerState sendPannerState(const EngineBinding& binding, const engine::Json& channel, const PannerSource& source,
		engine::ChannelFormat destination, bool channelSurround)
	{
		PannerState state;
		state.destination = destination;
		state.stereo = channel.at("format") == "stereo";
		const Json* send = sendOf(channel, source);
		if (send == nullptr)
			return state;
		state.linked = send->value("linkPan", false);
		Json surround = Json::object();
		if (!state.linked)
		{
			surround = send->value("surround", Json::object()); // project.get leaves the default settings out
			state.speakers = speakerStatesOf(*send);
		}
		else if (channelSurround)
		{
			surround = binding.playing(channel, "surround").at("surround");
			state.speakers = speakerStatesOf(channel);
		}
		state.pan = (state.linked ? binding.playing(channel, "pan") : *send).at("pan").get<double>();
		state.settings = engine::sectionsFromJson({{"surround", std::move(surround)}}).surround;
		return state;
	}

	engine::Json pannerParameters(const PannerSource& source, engine::Json values)
	{
		if (!source.own())
		{
			values[source.send != 0 ? "send" : "cue"] = source.send != 0 ? source.send : source.cue;
			values = {{source.send != 0 ? "sends" : "cueSends", Json::array({std::move(values)})}};
		}
		values["channel"] = source.channel;
		return values;
	}

	engine::Json pannerChangeParameters(const PannerSource& source, const Rml::Event& event)
	{
		Json parameters = Json::object();
		if (event.GetParameters().count("pan") != 0)
			parameters["pan"] = event.GetParameter<double>("pan", 0.0);
		Json surround = Json::object();
		for (const char* axis : {"front", "height", "rotation"})
			if (event.GetParameters().count(axis) != 0)
				surround[axis] = event.GetParameter<double>(axis, 0.0);
		if (!surround.empty())
			parameters["surround"] = std::move(surround);
		return pannerParameters(source, std::move(parameters));
	}

	engine::Json speakerClickStates(const engine::Json& channel, const std::string& speaker,
		const std::optional<engine::ChannelFormat>& destination, bool ctrl, bool shift, bool alt)
	{
		const Json& states = channel.value("speakerStates", Json::object());
		const Json mine = states.value(speaker, Json::object());
		const bool solo = mine.value("solo", false);
		const bool mute = mine.value("mute", false);
		const bool disabled = mine.value("disabled", false);
		// p. 829: click solos (Ctrl/Cmd-click solos this one alone), Shift-click mutes, Alt/Opt-click disables.
		Json speakers = Json::object();
		if (alt)
		{
			speakers[speaker] = {{"disabled", !disabled}};
		}
		else if (shift)
		{
			speakers[speaker] = {{"mute", !mute}};
		}
		else if (ctrl)
		{
			bool anyOtherSolo = false;
			if (destination)
				for (const engine::Speaker each : engine::speakers(*destination))
				{
					const std::string other = engine::speakerName(each);
					if (other != speaker && states.value(other, Json::object()).value("solo", false))
						anyOtherSolo = true;
				}
			const bool exclusive = !solo || anyOtherSolo; // a click on the only soloed speaker turns it off
			speakers[speaker] = {{"solo", exclusive}};
			if (exclusive && destination)
				for (const engine::Speaker each : engine::speakers(*destination))
				{
					const std::string other = engine::speakerName(each);
					if (other != speaker)
						speakers[other] = {{"solo", false}};
				}
		}
		else
		{
			speakers[speaker] = {{"solo", !solo}};
		}
		return speakers;
	}

	void PannerView::listen(Rml::Event& event)
	{
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (const int button = event.GetParameter("button", 0); button == 0 || button == 2)
				press(event);
			break;
		case Rml::EventId::Drag:
			if (m_dragging && m_button == 0)
				drag(event);
			break;
		case Rml::EventId::Mousemove:
			if (m_dragging && m_button == 2)
				drag(event);
			break;
		case Rml::EventId::Dragend:
		case Rml::EventId::Mouseup:
		case Rml::EventId::Dblclick:
			letGo();
			break;
		default:
			break;
		}
	}

	PannerView::PannerView(const Rml::String& tag) : Rml::Element(tag)
	{
		m_room = appendCurve(*this, "panner-room");
		m_lines = appendCurve(*this, "panner-overview-lines");
		m_head = widgets::appendPart(*this, "panner-head");
		m_distance = widgets::appendPart(*this, "panner-distance");
		m_distance->SetClass("text-small", true);
		m_distance->SetClass("hidden", true);
		m_handle = widgets::appendPart(*this, "panner-handle");
		m_left = widgets::appendPart(*this, "panner-side");
		m_left->SetClass("left", true);
		m_right = widgets::appendPart(*this, "panner-side");
		m_right->SetClass("right", true);
		m_effective = widgets::appendPart(*this, "panner-effective");
		m_effectiveLeft = widgets::appendPart(*this, "panner-effective");
		m_effectiveLeft->SetClass("left", true);
		m_effectiveRight = widgets::appendPart(*this, "panner-effective");
		m_effectiveRight->SetClass("right", true);
		for (const engine::ObjectZone zone : g_zones)
		{
			Rml::Element* marker = widgets::appendPart(*this, "panner-zone");
			marker->SetAttribute("objectzone", engine::objectZoneName(zone));
			marker->SetClass("hidden", true);
			m_zones.push_back(marker);
		}
		for (const Rml::EventId id : g_events)
			AddEventListener(id, &m_listener);
	}

	PannerView::~PannerView()
	{
		listenDocument(false);
		for (const Rml::EventId id : g_events)
			RemoveEventListener(id, &m_listener);
		if (m_gesture != 0) // it went in the middle of a drag
			EngineBinding::gestureEnded(m_gesture);
	}

	void PannerView::OnResize()
	{
		Rml::Element::OnResize();
		if (m_built)
			layout();
	}

	void PannerView::listenDocument(bool listening)
	{
		if (listening == m_documentListening)
			return;
		if (listening)
		{
			Rml::ElementDocument* document = GetOwnerDocument();
			if (document == nullptr)
				return;
			m_document = document->GetObserverPtr();
			m_documentListening = true;
			m_document->AddEventListener(Rml::EventId::Mousemove, &m_listener, true);
			m_document->AddEventListener(Rml::EventId::Mouseup, &m_listener, true);
			return;
		}
		m_documentListening = false;
		if (m_document)
		{
			m_document->RemoveEventListener(Rml::EventId::Mousemove, &m_listener, true);
			m_document->RemoveEventListener(Rml::EventId::Mouseup, &m_listener, true);
		}
		m_document.reset();
	}

	void PannerView::show(const PannerState& state)
	{
		PannerState shown = state;
		if (m_gesture != 0) // a drag is out: the position it dragged to stays ahead of the engine
		{
			shown.pan = m_state.pan;
			shown.settings.front = m_state.settings.front;
			shown.settings.height = m_state.settings.height;
			shown.settings.rotation = m_state.settings.rotation;
		}
		const bool sameLayout = m_built && m_state.destination == state.destination;
		m_state = shown;
		if (!sameLayout)
		{
			rebuild();
			m_built = true;
		}
		layout();
	}

	void PannerView::rebuild()
	{
		for (Rml::Element* button : m_speakers)
			RemoveChild(button);
		m_speakers.clear();
		if (ambisonics(m_state.destination) || !showsSpeakers(*this))
			return;
		const std::vector<engine::Speaker>& layout = engine::speakers(m_state.destination);
		for (const engine::Speaker speaker : layout)
		{
			// A speaker's name is the format's own label, as Ls or LFE, not a text to translate.
			const std::string name = engine::speakerName(speaker);
			Rml::XMLAttributes attributes;
			attributes["speaker"] = name;
			attributes["class"] = "panner-speaker";
			attributes["data-i18n-user"] = "";
			Rml::ElementPtr button = Rml::Factory::InstanceElement(this, "button", "button", attributes);
			button->SetInnerRML(name);
			button->SetAttribute("title", name);
			m_speakers.push_back(AppendChild(std::move(button)));
		}
	}

	Rml::Vector2<double> PannerView::viewPosition() const
	{
		const auto [u, v] = viewAxes(*this,
			engine::RoomPosition{m_state.pan, m_state.settings.front, m_state.settings.height}, m_state.destination);
		return {u, v};
	}

	double PannerView::overviewScale() const
	{
		if (!overview(*this))
			return 1.0;
		double extent = 1.0;
		const auto include = [&](const engine::RoomPosition& at)
		{
			const auto [ax, ay] = viewAxes(*this, at, m_state.destination);
			extent = std::max({extent, std::abs(ax), std::abs(ay)});
		};
		include(engine::RoomPosition{m_state.pan, m_state.settings.front, m_state.settings.height});
		if (m_state.stereo)
			for (int source = 0; source < 2; ++source)
				include(engine::sourcePosition(2, source, m_state.pan, m_state.settings));
		return 1.0 / extent;
	}

	Rml::Vector2<double> PannerView::screenOf(double x, double y) const
	{
		const double scale = overviewScale();
		const double centreX = (m_roomLeft + m_roomRight) / 2.0;
		const double centreY = (m_roomTop + m_roomBottom) / 2.0;
		const double halfW = (m_roomRight - m_roomLeft) / 2.0;
		const double halfH = (m_roomBottom - m_roomTop) / 2.0;
		return {centreX + (halfW * scale * x), centreY - (halfH * scale * y)};
	}

	void PannerView::layout()
	{
		if (m_room == nullptr || m_handle == nullptr)
			return;
		const bool rear = rearView(*this);
		const std::vector<engine::Speaker>& layout = engine::speakers(m_state.destination);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		if (!m_built || size.x <= 0.0F || size.y <= 0.0F)
			return;
		const auto width = static_cast<double>(size.x);
		const auto height = static_cast<double>(size.y);

		const Rml::Context* context = GetContext();
		const double dpRatio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0;
		// The speaker buttons' size, from the style sheets, so that they sit around the room without covering each
		// other or the source.
		double button = 22.0 * dpRatio;
		for (Rml::Element* speaker : m_speakers)
		{
			const Rml::Vector2f box = speaker->GetBox().GetSize(Rml::BoxArea::Border);
			button = std::max({button, static_cast<double>(box.x), static_cast<double>(box.y)});
			const Rml::ComputedValues& style = speaker->GetComputedValues();
			button = std::max({button, static_cast<double>(Rml::ResolveValue(style.width(), size.x)),
				static_cast<double>(Rml::ResolveValue(style.height(), size.y))});
		}
		const double gap = button * 0.15;
		const double step = button + gap;
		// Between the buttons and the room, and around the handles at the walls: a button's width, or half the largest
		// handle where there are no buttons, so that the room fills the view in the mixers' miniatures.
		const double separation = m_speakers.empty() ? (9.0 * dpRatio) : (button * 0.6);

		// Each speaker belongs to an edge of the room, at an anchor from -1 to 1 along it.
		enum class Edge : std::uint8_t
		{
			Top,
			Bottom,
			Left,
			Right,
		};
		struct Slot
		{
			size_t index = 0; // in m_speakers
			Edge edge = Edge::Top;
			double anchor = 0.0;
		};
		std::vector<Slot> slots;
		double topBand = 0.0;
		double bottomBand = 0.0;
		double leftBand = 0.0;
		double rightBand = 0.0;
		double topButtons = 0.0;
		double bottomButtons = 0.0;
		double leftButtons = 0.0;
		double rightButtons = 0.0;
		size_t rowsTop = 0;
		size_t rowsBottom = 0;
		size_t colsLeft = 0;
		size_t colsRight = 0;
		if (m_speakers.empty())
		{
			const double marginX = std::min(separation, width * 0.25);
			const double marginY = std::min(separation, height * 0.25);
			leftBand = rightBand = marginX;
			topBand = bottomBand = marginY;
		}
		else
		{
			for (size_t i = 0; i < m_speakers.size() && i < layout.size(); ++i)
			{
				const engine::Speaker speaker = layout[i];
				Slot slot;
				slot.index = i;
				if (speaker == engine::Speaker::Lfe)
				{
					// LFE has no place in the room: outside its bottom edge.
					slot.edge = Edge::Bottom;
					slot.anchor = 0.0;
				}
				else
				{
					const engine::RoomPosition at = engine::speakerPosition(speaker);
					const auto [u, v] = viewAxes(*this, at, m_state.destination);
					if (at.y == 0.0 && std::abs(at.x) == 1.0 && at.z == 0.0)
					{
						// The side speakers stay at the sides in the rear view too.
						slot.edge = at.x < 0.0 ? Edge::Left : Edge::Right;
						slot.anchor = 0.0;
					}
					else if (v >= std::abs(u))
					{
						slot.edge = Edge::Top;
						slot.anchor = u;
					}
					else if (-v >= std::abs(u))
					{
						slot.edge = Edge::Bottom;
						slot.anchor = u;
					}
					else
					{
						slot.edge = u < 0.0 ? Edge::Left : Edge::Right;
						slot.anchor = v;
					}
				}
				slots.push_back(slot);
			}
			const auto countOn = [&slots](Edge edge)
			{
				return static_cast<size_t>(
					std::count_if(slots.begin(), slots.end(), [edge](const Slot& slot) { return slot.edge == edge; }));
			};
			const size_t counts[] = {
				countOn(Edge::Top), countOn(Edge::Bottom), countOn(Edge::Left), countOn(Edge::Right)};
			const auto bandCount = [&](size_t count, double span)
			{
				if (count == 0)
					return size_t{0};
				const size_t perRow = std::max<size_t>(1, static_cast<size_t>(std::floor((span + gap) / step)));
				return (count + perRow - 1) / perRow;
			};
			for (int pass = 0; pass < 3; ++pass)
			{
				rowsTop = bandCount(counts[0], width);
				rowsBottom = bandCount(counts[1], width);
				topBand = std::min(static_cast<double>(rowsTop) * step, height * 0.35);
				bottomBand = std::min(static_cast<double>(rowsBottom) * step, height * 0.35);
				const double openHeight = std::max(step, height - topBand - bottomBand - (2.0 * separation));
				colsLeft = bandCount(counts[2], openHeight);
				colsRight = bandCount(counts[3], openHeight);
				leftBand = std::min(static_cast<double>(colsLeft) * step, width * 0.35);
				rightBand = std::min(static_cast<double>(colsRight) * step, width * 0.35);
			}
			topBand = std::min(topBand + separation, height * 0.45);
			bottomBand = std::min(bottomBand + separation, height * 0.45);
			leftBand = std::min(leftBand + separation, width * 0.45);
			rightBand = std::min(rightBand + separation, width * 0.45);
			topButtons = rowsTop == 0 ? 0.0 : (topBand - separation);
			bottomButtons = rowsBottom == 0 ? 0.0 : (bottomBand - separation);
			leftButtons = colsLeft == 0 ? 0.0 : (leftBand - separation);
			rightButtons = colsRight == 0 ? 0.0 : (rightBand - separation);
		}
		const auto spacingFor = [&](size_t bandCountValue, double band)
		{
			if (bandCountValue <= 1)
				return 0.0;
			return std::max(0.0, (band - button - gap) / static_cast<double>(bandCountValue - 1));
		};
		const double topSpacing = spacingFor(rowsTop, topButtons);
		const double bottomSpacing = spacingFor(rowsBottom, bottomButtons);
		const double leftSpacing = spacingFor(colsLeft, leftButtons);
		const double rightSpacing = spacingFor(colsRight, rightButtons);
		// The buttons around the room: the room is inside the margins, centred.
		m_roomLeft = leftBand / width;
		m_roomRight = 1.0 - (rightBand / width);
		m_roomTop = topBand / height;
		m_roomBottom = 1.0 - (bottomBand / height);
		// The room's outline, scaled as the handles are in overview mode; a Curve's values count from the bottom, while
		// screenOf counts from the top.
		const Rml::Vector2<double> rightTop = screenOf(1.0, 1.0);
		const Rml::Vector2<double> leftBottom = screenOf(-1.0, -1.0);
		const double left = leftBottom.x;
		const double right = rightTop.x;
		const double top = rightTop.y;
		const double bottom = leftBottom.y;
		m_room->SetClass("overview", overview(*this));
		auto* roomCurve = static_cast<Curve*>(m_room);
		roomCurve->setVirginTerritory(true);
		roomCurve->setPoints({curvePoint({left, top}), curvePoint({right, top}), curvePoint({right, bottom}),
			curvePoint({left, bottom}), curvePoint({left, top}, true)});

		const auto percent = [](double fraction) { return std::to_string(fraction * 100.0) + "%"; };
		const auto placeAt = [&](Rml::Element* element, double x, double y)
		{
			element->SetProperty("left", percent(x));
			element->SetProperty("top", percent(y));
		};
		const auto mapX = [&](double anchor)
		{ return leftBand + (((anchor + 1.0) / 2.0) * (width - leftBand - rightBand)); };
		const auto mapY = [&](double anchor)
		{ return topBand + (((1.0 - anchor) / 2.0) * (height - topBand - bottomBand)); };
		// The listener's head sits at the room's center, and is as big as the field: a tenth of the room across at
		// 0 %, nearly a third at 100 % (p. 857), and as much of the room again while overview mode draws it smaller.
		// Only an Ambisonics destination plays its sources at a distance from the listener, so only there do the head
		// and, below it, the distance the Field Size sets show (setDistance); on a speaker destination the Field Size
		// has no effect and its knob is disabled, so a head would be a circle of the room's middle that nothing means.
		const double roomSpan =
			std::min((m_roomRight - m_roomLeft) * width, (m_roomBottom - m_roomTop) * height) / dpRatio;
		const double field = std::clamp(m_state.settings.fieldSize, 0.0, 100.0) / 100.0;
		const double headSize = roomSpan * (0.1 + (0.2 * field)) * overviewScale();
		const bool headShown = ambisonics(m_state.destination);
		m_head->SetClass("hidden", !headShown);
		m_distance->SetClass("hidden", !headShown || m_distanceText.empty());
		const Rml::Vector2<double> middle = screenOf(0.0, 0.0);
		m_head->SetProperty("width", std::to_string(headSize) + "dp");
		m_head->SetProperty("height", std::to_string(headSize) + "dp");
		placeAt(m_head, middle.x, middle.y);
		// The distance's top edge, a little below the head's bottom edge, which the stylesheet puts it under.
		placeAt(m_distance, middle.x, middle.y + ((((headSize * dpRatio) / 2.0) + (4.0 * dpRatio)) / height));
		for (size_t i = 0; i < m_speakers.size() && i < layout.size(); ++i)
		{
			Rml::Element* element = m_speakers[i];
			const uint8_t flags = m_state.speakers.at(layout[i]);
			setFlag(*element, "disabled", m_state.linked);
			element->SetClass("solo", (flags & engine::SpeakerStates::Solo) != 0);
			element->SetClass("muted", (flags & engine::SpeakerStates::Mute) != 0);
			element->SetClass("disabled", (flags & engine::SpeakerStates::Disabled) != 0);
		}
		const auto placeHorizontal = [&](Edge edge, size_t rows, double spacing)
		{
			if (rows == 0)
				return;
			std::vector<Slot> edgeSlots;
			for (const Slot& slot : slots)
				if (slot.edge == edge)
					edgeSlots.push_back(slot);
			std::sort(edgeSlots.begin(), edgeSlots.end(),
				[](const Slot& a, const Slot& b)
				{
					if (a.anchor != b.anchor)
						return a.anchor < b.anchor;
					return a.index < b.index;
				});
			const size_t count = edgeSlots.size();
			const size_t perRow = (count + rows - 1) / rows;
			for (size_t row = 0; row < rows; ++row)
			{
				const size_t begin = row * perRow;
				const size_t end = std::min(count, begin + perRow);
				if (begin >= end)
					continue;
				const double y = edge == Edge::Top
					? topButtons - gap - (button / 2.0) - (static_cast<double>(row) * spacing)
					: height - bottomButtons + gap + (button / 2.0) + (static_cast<double>(row) * spacing);
				std::vector<double> centres;
				for (size_t i = begin; i < end;)
				{
					size_t j = i + 1;
					while (j < end && edgeSlots[j].anchor == edgeSlots[i].anchor)
						++j;
					const size_t group = j - i;
					const size_t first = centres.size();
					const double desired = mapX(edgeSlots[i].anchor);
					for (size_t k = 0; k < group; ++k)
						centres.push_back(
							desired + ((static_cast<double>(k) - (static_cast<double>(group - 1) / 2.0)) * step));
					const double shiftLeft = std::max(0.0, (button / 2.0) - centres[first]);
					const double shiftRight =
						std::max(0.0, (centres.back() + (button / 2.0)) - (width - (button / 2.0)));
					if (shiftLeft > 0.0)
						for (size_t k = first; k < centres.size(); ++k)
							centres[k] += shiftLeft;
					else if (shiftRight > 0.0)
						for (size_t k = first; k < centres.size(); ++k)
							centres[k] -= shiftRight;
					i = j;
				}
				for (size_t k = 1; k < centres.size(); ++k)
					centres[k] = std::max(centres[k], centres[k - 1] + step);
				if (!centres.empty() && centres.back() + (button / 2.0) > width)
				{
					const double overflow = centres.back() + (button / 2.0) - width;
					for (double& centre : centres)
						centre = std::max(button / 2.0, centre - overflow);
				}
				for (size_t k = 0; k < centres.size(); ++k)
					placeAt(m_speakers[edgeSlots[begin + k].index], centres[k] / width, y / height);
			}
		};
		const auto placeVertical = [&](Edge edge, size_t cols, double spacing)
		{
			if (cols == 0)
				return;
			std::vector<Slot> edgeSlots;
			for (const Slot& slot : slots)
				if (slot.edge == edge)
					edgeSlots.push_back(slot);
			std::sort(edgeSlots.begin(), edgeSlots.end(),
				[](const Slot& a, const Slot& b)
				{
					if (a.anchor != b.anchor)
						return a.anchor < b.anchor;
					return a.index < b.index;
				});
			const size_t count = edgeSlots.size();
			const size_t perColumn = (count + cols - 1) / cols;
			const double top = topBand + (button / 2.0);
			const double bottom = height - bottomBand - (button / 2.0);
			for (size_t col = 0; col < cols; ++col)
			{
				const size_t begin = col * perColumn;
				const size_t end = std::min(count, begin + perColumn);
				if (begin >= end)
					continue;
				const double x = edge == Edge::Left
					? leftButtons - gap - (button / 2.0) - (static_cast<double>(col) * spacing)
					: width - rightButtons + gap + (button / 2.0) + (static_cast<double>(col) * spacing);
				std::vector<double> centres;
				for (size_t i = begin; i < end;)
				{
					size_t j = i + 1;
					while (j < end && edgeSlots[j].anchor == edgeSlots[i].anchor)
						++j;
					const size_t group = j - i;
					const size_t first = centres.size();
					const double desired = mapY(edgeSlots[i].anchor);
					for (size_t k = 0; k < group; ++k)
						centres.push_back(
							desired + ((static_cast<double>(k) - (static_cast<double>(group - 1) / 2.0)) * step));
					const double shiftUp = std::max(0.0, top - centres[first]);
					const double shiftDown = std::max(0.0, centres.back() - bottom);
					if (shiftUp > 0.0)
						for (size_t k = first; k < centres.size(); ++k)
							centres[k] += shiftUp;
					else if (shiftDown > 0.0)
						for (size_t k = first; k < centres.size(); ++k)
							centres[k] -= shiftDown;
					i = j;
				}
				for (size_t k = 1; k < centres.size(); ++k)
					centres[k] = std::max(centres[k], centres[k - 1] + step);
				for (size_t k = 0; k < centres.size(); ++k)
					placeAt(m_speakers[edgeSlots[begin + k].index], x / width, centres[k] / height);
			}
		};
		placeHorizontal(Edge::Top, rowsTop, topSpacing);
		placeHorizontal(Edge::Bottom, rowsBottom, bottomSpacing);
		placeVertical(Edge::Left, colsLeft, leftSpacing);
		placeVertical(Edge::Right, colsRight, rightSpacing);

		// The active speaker zones of the Object Mode (p. 854), as small squares around the top view's room.
		const bool showZones = !rear && m_state.objectMode && !ambisonics(m_state.destination);
		for (size_t i = 0; i < m_zones.size() && i < g_zones.size(); ++i)
		{
			Rml::Element* marker = m_zones[i];
			marker->SetClass("hidden", !showZones);
			if (!showZones)
			{
				marker->SetClass("active", false);
				continue;
			}
			const bool active = (m_state.settings.objectZones & static_cast<uint8_t>(g_zones[i])) != 0;
			marker->SetClass("active", active);
			double x = 0.5;
			double y = 0.5;
			switch (g_zones[i])
			{
			case engine::ObjectZone::Front:
				y = m_roomTop / 2.0;
				break;
			case engine::ObjectZone::Rear:
				y = (m_roomBottom + 1.0) / 2.0;
				break;
			case engine::ObjectZone::Left:
				x = m_roomLeft / 2.0;
				break;
			case engine::ObjectZone::Right:
				x = (m_roomRight + 1.0) / 2.0;
				break;
			}
			placeAt(marker, x, y);
		}

		// The position handle, always shown, and a stereo source's two sides around it.
		const engine::RoomPosition centre{m_state.pan, m_state.settings.front, m_state.settings.height};
		const auto [cx, cy] = viewAxes(*this, centre, m_state.destination);
		const Rml::Vector2<double> centreAt = screenOf(cx, cy);
		placeAt(m_handle, centreAt.x, centreAt.y);
		const double positionSize =
			rear ? 14.0 - (4.0 * centre.y) : 10.0 + (8.0 * effectiveHeight(centre.z, m_state.destination));
		m_handle->SetProperty("width", std::to_string(positionSize) + "dp");
		m_handle->SetProperty("height", std::to_string(positionSize) + "dp");
		m_handle->SetClass("hidden", false);
		std::vector<CurvePoint> lines;
		const auto addLine = [&lines](const Rml::Vector2<double>& from, const Rml::Vector2<double>& to)
		{
			CurvePoint start = curvePoint(from);
			CurvePoint end = curvePoint(to);
			if (start.position > end.position)
				std::swap(start, end);
			end.terminator = true;
			lines.push_back(start);
			lines.push_back(end);
		};
		if (m_state.stereo)
		{
			for (int source = 0; source < 2; ++source)
			{
				Rml::Element* handle = source == 0 ? m_left : m_right;
				Rml::Element* effective = source == 0 ? m_effectiveLeft : m_effectiveRight;
				const engine::RoomPosition at = engine::sourcePosition(2, source, m_state.pan, m_state.settings);
				const auto [ax, ay] = viewAxes(*this, at, m_state.destination);
				const Rml::Vector2<double> where = screenOf(ax, ay);
				placeAt(handle, where.x, where.y);
				const double sideSize =
					rear ? 14.0 - (4.0 * at.y) : 10.0 + (8.0 * effectiveHeight(at.z, m_state.destination));
				handle->SetProperty("width", std::to_string(sideSize) + "dp");
				handle->SetProperty("height", std::to_string(sideSize) + "dp");
				handle->SetClass("hidden", false);
				const bool outside = overview(*this) && (std::abs(ax) > 1.0 || std::abs(ay) > 1.0);
				if (outside)
				{
					const Rml::Vector2<double> wall = screenOf(std::clamp(ax, -1.0, 1.0), std::clamp(ay, -1.0, 1.0));
					addLine(where, wall);
					placeAt(effective, wall.x, wall.y);
				}
				effective->SetClass("hidden", !outside);
			}
			m_effective->SetClass("hidden", true);
		}
		else
		{
			m_left->SetClass("hidden", true);
			m_right->SetClass("hidden", true);
			m_effectiveLeft->SetClass("hidden", true);
			m_effectiveRight->SetClass("hidden", true);
			const bool outside = overview(*this) && (std::abs(cx) > 1.0 || std::abs(cy) > 1.0);
			if (outside)
			{
				const Rml::Vector2<double> wall = screenOf(std::clamp(cx, -1.0, 1.0), std::clamp(cy, -1.0, 1.0));
				addLine(centreAt, wall);
				placeAt(m_effective, wall.x, wall.y);
			}
			m_effective->SetClass("hidden", !outside);
		}
		if (auto* curve = static_cast<Curve*>(m_lines))
		{
			curve->setVirginTerritory(true);
			curve->setPoints(std::move(lines));
		}
	}

	Rml::Vector2<double> PannerView::roomAt(const Rml::Event& event)
	{
		const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const double x = static_cast<double>(event.GetParameter("mouse_x", 0.0F) - origin.x) /
			std::max(static_cast<double>(size.x), 1.0);
		const double y = static_cast<double>(event.GetParameter("mouse_y", 0.0F) - origin.y) /
			std::max(static_cast<double>(size.y), 1.0);
		const double scale = overviewScale();
		const double centreX = (m_roomLeft + m_roomRight) / 2.0;
		const double centreY = (m_roomTop + m_roomBottom) / 2.0;
		const double halfW = std::max((m_roomRight - m_roomLeft) / 2.0, 1e-6);
		const double halfH = std::max((m_roomBottom - m_roomTop) / 2.0, 1e-6);
		// The room's coordinates, -1 to 1 across and from the floor or rear to the top or front; the drag clamps
		// them to the room, whose walls the source plays on outside of it.
		return {((x - centreX) / halfW) / scale, ((centreY - y) / halfH) / scale};
	}

	void PannerView::restrict(double& x, double& y, const Rml::Event& event, bool jump) const
	{
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		// The movement restriction (p. 823): a modifier key while dragging, else the view's restriction attribute.
		auto restriction = GetAttribute<Rml::String>("restriction", "none");
		if (!jump)
		{
			if (held("ctrl_key") || held("meta_key"))
				restriction = held("shift_key") ? "vertical" : "horizontal";
			else if (held("alt_key"))
				restriction = held("shift_key") ? "antidiagonal" : "diagonal";
			else if (held("shift_key"))
				restriction = "fine";
		}
		if (restriction == "horizontal")
		{
			y = m_at.y;
		}
		else if (restriction == "vertical")
		{
			x = m_at.x;
		}
		else if (restriction == "diagonal")
		{
			y = x + (m_at.y - m_at.x);
		}
		else if (restriction == "antidiagonal")
		{
			y = -x + (m_at.y + m_at.x);
		}
		else if (restriction == "fine")
		{
			x = m_at.x + ((x - m_at.x) * g_fine);
			y = m_at.y + ((y - m_at.y) * g_fine);
		}
		x = std::clamp(x, -1.0, 1.0);
		y = std::clamp(y, -1.0, 1.0);
	}

	void PannerView::place(double x, double y)
	{
		if (rearView(*this))
			moveTo(
				x, m_state.settings.front, heightOf(*this, y, m_state.destination), m_state.settings.rotation, 0, true);
		else
			moveTo(x, y, m_state.settings.height, m_state.settings.rotation, 0, true);
	}

	void PannerView::press(Rml::Event& event)
	{
		letGo();
		// A press on a speaker button solos, mutes or disables it (p. 829); it doesn't move the source. A linked send's
		// panner follows its channel's.
		if (event.GetTargetElement()->HasAttribute("speaker") || m_state.linked)
			return;
		m_button = event.GetParameter("button", 0);
		const Rml::Vector2<double> at = roomAt(event);
		m_startMouse = at;
		m_relative = m_button == 2;
		m_jump = false;
		m_dragging = true;
		const bool rear = rearView(*this);
		m_at = viewPosition();
		m_hidden = rear ? m_state.settings.front : effectiveHeight(m_state.settings.height, m_state.destination);
		if (m_button == 2)
		{
			// The view drags with the middle button: stop the press so RmlUi doesn't start autoscrolling the mixer.
			event.StopPropagation();
			listenDocument(true);
			return;
		}
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		if ((held("ctrl_key") || held("meta_key")) && held("alt_key") && held("shift_key"))
		{
			// Jump to Positioning Handle (p. 823): the drag moves the source from where it is, wherever the mouse is.
			m_jump = true;
			m_relative = true;
			return;
		}
		// A click places the source there (p. 823), with the restriction applied from where it was. In the miniature
		// views the first Drag starts moving instead, so that a double click opening the window leaves the source.
		if (miniature(*this))
			return;
		double x = at.x;
		double y = at.y;
		restrict(x, y, event, false);
		place(x, y);
		m_at = viewPosition();
	}

	void PannerView::drag(const Rml::Event& event)
	{
		const Rml::Vector2<double> at = roomAt(event);
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		const double rotation = m_state.settings.rotation;
		if (m_button == 2) // a middle-button drag: the height in the top view, the front in the rear view (p. 819)
		{
			const double fine = held("shift_key") ? g_fine : 1.0;
			const double changed = m_hidden + ((at.y - m_startMouse.y) * fine);
			if (rearView(*this))
			{
				moveTo(m_state.pan, std::clamp(changed, -1.0, 1.0), m_state.settings.height, rotation, 0, true);
			}
			else
			{
				const double floor = ambisonics(m_state.destination) ? -1.0 : 0.0;
				moveTo(m_state.pan, m_state.settings.front, std::clamp(changed, floor, 1.0), rotation, 0, true);
			}
			return;
		}
		double x = m_relative ? m_at.x + (at.x - m_startMouse.x) : at.x;
		double y = m_relative ? m_at.y + (at.y - m_startMouse.y) : at.y;
		restrict(x, y, event, m_jump);
		place(x, y);
	}

	void PannerView::letGo()
	{
		listenDocument(false);
		m_dragging = false;
		m_relative = false;
		m_jump = false;
		m_changed.clear();
		m_externalGesture = 0;
		if (const int gesture = std::exchange(m_gesture, 0); gesture != 0)
			EngineBinding::gestureEnded(gesture);
	}

	void PannerView::moveTo(double pan, double front, double height, double rotation, int gesture, bool held)
	{
		if (m_state.linked) // also when it was linked in the middle of a drag
			return;
		if (pan == m_state.pan && front == m_state.settings.front && height == m_state.settings.height &&
			rotation == m_state.settings.rotation)
			return;
		int sent = gesture;
		if (held)
		{
			if (m_gesture == 0)
				m_gesture = widgets::nextGesture();
			sent = m_gesture;
		}
		else if (gesture == 0)
		{
			m_changed.clear();
		}
		else if (gesture != m_externalGesture)
		{
			m_externalGesture = gesture;
			m_changed.clear();
		}
		if (pan != m_state.pan)
			m_changed["pan"] = pan;
		if (front != m_state.settings.front)
			m_changed["front"] = front;
		if (height != m_state.settings.height)
			m_changed["height"] = height;
		if (rotation != m_state.settings.rotation)
			m_changed["rotation"] = rotation;
		m_state.pan = pan;
		m_state.settings.front = front;
		m_state.settings.height = height;
		m_state.settings.rotation = rotation;
		layout();
		dispatch(sent);
	}

	void PannerView::dispatch(int gesture)
	{
		Rml::Dictionary parameters;
		for (const auto& [axis, value] : m_changed)
			parameters[axis] = value;
		parameters["gesture"] = gesture;
		DispatchEvent(Rml::EventId::Change, parameters);
	}

	void PannerView::setDistance(const std::string& text)
	{
		if (m_distance == nullptr || text == m_distanceText)
			return;
		m_distanceText = text;
		// A speaker destination plays no distance from the listener (layout).
		m_distance->SetClass("hidden", text.empty() || !ambisonics(m_state.destination));
		if (!text.empty())
			widgets::showText(*m_distance, text);
	}

	double PannerView::angle() const
	{
		return std::atan2(m_state.pan, m_state.settings.front) * 180.0 / g_pi;
	}

	void PannerView::orbit(double degrees, int gesture)
	{
		const double radius = std::max(std::abs(m_state.pan), std::abs(m_state.settings.front));
		if (radius <= 0.0)
			return;
		const double delta = std::remainder(degrees - angle(), 360.0);
		const double radians = degrees * g_pi / 180.0;
		const double sine = std::sin(radians);
		const double cosine = std::cos(radians);
		const double extent = std::max(std::abs(sine), std::abs(cosine));
		if (extent <= 0.0)
			return;
		const double pan = std::clamp(radius * sine / extent, -1.0, 1.0);
		const double front = std::clamp(radius * cosine / extent, -1.0, 1.0);
		const double rotation =
			m_state.stereo ? normalizedDegrees(m_state.settings.rotation + delta) : m_state.settings.rotation;
		moveTo(pan, front, m_state.settings.height, rotation, gesture, false);
	}

	void PannerView::counterShot()
	{
		const double radius = std::max(std::abs(m_state.pan), std::abs(m_state.settings.front));
		if (radius <= 0.0)
		{
			if (m_state.stereo) // at the center there is no position to turn, only the sides
				moveTo(m_state.pan, m_state.settings.front, m_state.settings.height,
					normalizedDegrees(m_state.settings.rotation + 180.0), 0, false);
			return;
		}
		orbit(angle() + 180.0);
	}

	void PannerView::radius(double share, int gesture)
	{
		const double distance = std::clamp(share, 0.0, 1.0);
		const double radians = angle() * g_pi / 180.0;
		const double sine = std::sin(radians);
		const double cosine = std::cos(radians);
		const double extent = std::max(std::abs(sine), std::abs(cosine));
		if (extent <= 0.0)
			return;
		const double pan = std::clamp(distance * sine / extent, -1.0, 1.0);
		const double front = std::clamp(distance * cosine / extent, -1.0, 1.0);
		moveTo(pan, front, m_state.settings.height, m_state.settings.rotation, gesture, false);
	}

	PannerPanel::PannerPanel(
		EngineBinding& binding, const StringTable& strings, ProjectReads& reads, Rml::Element& root)
		: m_binding(binding), m_strings(strings), m_reads(reads), m_stepOwner(binding.stepOwner("panner")),
		  m_root(root.GetObserverPtr()), m_reset(binding.on("project.reset",
											 [this](const engine::Event&)
											 {
												 m_source = {};
												 m_channelData = engine::Json();
												 m_destination.reset();
												 m_hasPanner = false;
												 m_stale = true;
												 fill();
											 })),
		  m_automation(binding.on("automation.values",
			  [this](const engine::Event&)
			  {
				  if (m_source.channel == 0 || m_channelData.is_null())
					  return;
				  const std::set<std::string>& moved = m_binding.moved(m_source.channel);
				  if (moved.count("pan") != 0 || moved.count("surround") != 0)
					  fill();
			  }))
	{
		for (const Rml::EventId id : g_panelEvents)
			root.AddEventListener(id, this, true);
		setRestriction("none");
	}

	PannerPanel::~PannerPanel()
	{
		*m_alive = false;
		if (m_root)
			for (const Rml::EventId id : g_panelEvents)
				m_root->RemoveEventListener(id, this, true);
	}

	void PannerPanel::show(const PannerSource& source)
	{
		m_source = source;
		m_stale = true;
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					takeChannel(result.value);
					fill();
				}
			});
	}

	void PannerPanel::update(const engine::Json& project, uint64_t loads)
	{
		if (!m_stale && loads == m_loads)
			return;
		m_stale = false;
		m_loads = loads;
		takeChannel(project);
		fill();
	}

	void PannerPanel::takeChannel(const engine::Json& project)
	{
		m_channelData = engine::Json();
		m_destination.reset();
		m_hasPanner = false;
		m_channelSurround = false;
		m_objectMode = false;
		if (m_source.channel == 0)
			return;
		if (const auto channels = project.find("channels"); channels != project.end() && channels->is_array())
			for (const engine::Json& each : *channels)
				if (each.at("id") == m_source.channel)
				{
					m_channelData = each;
					m_channelSurround = pannerOf(project, each) == engine::Panner::Surround;
					if (m_source.own())
					{
						m_destination = destinationFormatOf(project, each);
						m_hasPanner = m_channelSurround;
						m_objectMode = objectSourceChannel(project, m_source.channel);
						return;
					}
					m_destination = sendFormatOf(project, each, m_source);
					const std::optional<engine::ChannelFormat> format =
						engine::formatFromName(each.at("format").get<std::string>());
					m_hasPanner = format && m_destination &&
						engine::sendPannerFor(*format, *m_destination) == engine::Panner::Surround;
					m_track.clear();
					for (const engine::Json& track : project.value("tracks", engine::Json::array()))
						if (track.value("channel", uint64_t{0}) == m_source.channel)
							m_track = track.at("name").get<std::string>();
					return;
				}
	}

	std::string PannerPanel::stepKey() const
	{
		return m_stepOwner + "channel " + std::to_string(m_source.channel) + " send " + std::to_string(m_source.send) +
			" cue " + std::to_string(m_source.cue) + " panner";
	}

	PannerState PannerPanel::stateOf() const
	{
		if (!m_source.own() && m_destination)
			return sendPannerState(m_binding, m_channelData, m_source, *m_destination, m_channelSurround);
		PannerState state;
		if (m_destination)
			state.destination = *m_destination;
		state.stereo = m_channelData.at("format").get<std::string>() == "stereo";
		state.objectMode = m_objectMode;
		state.pan = m_binding.playing(m_channelData, "pan").at("pan").get<double>();
		state.settings =
			engine::sectionsFromJson({{"surround", m_binding.playing(m_channelData, "surround").at("surround")}})
				.surround;
		state.speakers = speakerStatesOf(m_channelData);
		return state;
	}

	void PannerPanel::fill()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		root.SetClass("no-panner", !m_hasPanner);
		root.SetClass("object-mode", m_hasPanner && m_objectMode);
		root.SetClass("send", !m_source.own());
		if (!m_hasPanner || m_channelData.is_null())
			return;
		// While a change waits for the engine, what the controls show stays ahead of it; update() fills again once it
		// went out.
		if (m_binding.sending(stepKey()))
		{
			m_stale = true;
			return;
		}
		const PannerState state = stateOf();
		auto* top = dynamic_cast<PannerView*>(root.QuerySelector("#panner-top"));
		auto* rear = dynamic_cast<PannerView*>(root.QuerySelector("#panner-rear"));
		if (top != nullptr)
			top->show(state);
		if (rear != nullptr)
			rear->show(state);
		// Whose panner a send's window shows, and whether it follows its channel's.
		root.SetClass("linked", state.linked);
		if (Rml::Element* track = root.QuerySelector("#panner-track"))
			setText(*track, m_source.own() ? std::string() : m_track);
		if (Rml::Element* name = root.QuerySelector("#panner-send"); name != nullptr && !m_source.own())
			setText(*name,
				m_strings.text(m_source.send != 0 ? "panner.send" : "panner.cueSend",
					{{"number", std::to_string(m_source.send != 0 ? m_source.send : m_source.cue)}}));
		for (const char* control : {"#panner-orbit", "#panner-radius", "#panner-counter-shot", "#panner-reset"})
			if (Rml::Element* element = root.QuerySelector(control))
				setFlag(*element, "disabled", state.linked);
		// The Orbit Center and Radius controls show the source's angle from the front and distance from the center
		// (p. 826).
		if (top != nullptr)
		{
			if (Rml::Element* orbit = root.QuerySelector("#panner-orbit"))
				orbit->SetAttribute("value", widgets::format(static_cast<float>(top->angle())));
			if (Rml::Element* radius = root.QuerySelector("#panner-radius"))
				radius->SetAttribute("value",
					widgets::format(
						static_cast<float>(std::max(std::abs(state.pan), std::abs(state.settings.front)) * 100.0)));
		}
		// The knobs for the pan and the panner's settings (pp. 816-817): the pan and surround values, and the bypass
		// button. The settings without effect on the channel's format and destination are disabled (pp. 816-818).
		const bool mono = m_channelData.at("format").get<std::string>() == "mono";
		const bool speakerDestination = m_destination.has_value() && !ambisonics(*m_destination);
		const bool ambisonicsDestination = m_destination.has_value() && ambisonics(*m_destination);
		const bool topSpeakers = speakerDestination && hasTopSpeakers(*m_destination);
		const bool lfe = m_destination.has_value() && hasLfe(*m_destination);
		Rml::ElementList controls;
		root.QuerySelectorAll(controls, ".panner-controls [param]");
		for (Rml::Element* control : controls)
		{
			const std::string param = attribute(*control, "param");
			if (param == "panBypass" || param == "surround.speakerSnap")
			{
				const bool on =
					param == "panBypass" ? m_channelData.value("panBypass", false) : state.settings.speakerSnap;
				setFlag(*control, "checked", on);
				continue;
			}
			double number = 0.0;
			bool disabled = false; // for its format; a linked send's are all disabled
			if (param == "pan")
			{
				number = state.pan;
			}
			else if (param == "surround.objectSize")
			{
				number = state.settings.objectSize;
				disabled = state.settings.speakerSnap;
			}
			else if (param.rfind("surround.", 0) == 0)
			{
				const engine::SurroundField* field = pannerField(param.substr(9));
				if (field == nullptr)
					continue;
				number = state.settings.*field->member;
				if (param == "surround.width" || param == "surround.rotation")
					disabled = mono;
				else if (param == "surround.centerDistribution" || param == "surround.frontDivergence" ||
					param == "surround.sideDivergence" || param == "surround.rearDivergence")
					disabled = ambisonicsDestination;
				else if (param == "surround.height")
					disabled = speakerDestination && !topSpeakers;
				else if (param == "surround.heightDivergence")
					disabled = !topSpeakers;
				else if (param == "surround.lfe")
					disabled = !lfe;
				else if (param == "surround.sourceSize" || param == "surround.fieldSize")
					disabled = speakerDestination;
			}
			else
			{
				continue;
			}
			setFlag(*control, "disabled", disabled || state.linked);
			const std::string text = widgets::format(static_cast<float>(number));
			if (attribute(*control, "value") != text)
				control->SetAttribute("value", text);
		}
		// The Field Size knob's tooltip, and the views while the mouse is on it, say how far it plays the source,
		// in metres (p. 857): an Ambisonics destination hears it, and the distance follows the field's size. One
		// decimal is enough for the seven digits the room's radius can give.
		m_distanceText = m_strings.text("panner.fieldDistance",
			{{"distance", widgets::format(static_cast<float>(engine::pannerFieldDistance(state.settings)), 1)}});
		if (Rml::Element* fieldSize = root.QuerySelector("#panner-fieldSize"))
		{
			const std::string tip = m_strings.text("panner.fieldSizeTip", {{"distance", m_distanceText}});
			if (attribute(*fieldSize, "title") != tip)
				fieldSize->SetAttribute("title", tip);
		}
		if (m_distanceShown)
			showDistance();
		Rml::ElementList zoneButtons;
		root.QuerySelectorAll(zoneButtons, ".panner-zone-toggle");
		for (Rml::Element* button : zoneButtons)
		{
			const std::optional<engine::ObjectZone> zone = engine::objectZoneFromName(attribute(*button, "objectzone"));
			const bool on = zone.has_value() && (state.settings.objectZones & static_cast<uint8_t>(*zone)) != 0;
			setFlag(*button, "checked", on);
		}
		// The Rear View pan area comes with the extended display (p. 819).
		if (const Rml::Element* extended = root.QuerySelector("[control=extended]"))
			root.SetClass("extended", extended->IsClassSet("checked"));
	}

	void PannerPanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root || !m_root->Contains(target))
			return;
		const Rml::EventId kind = event.GetId();
		if (kind == Rml::EventId::Mouseover || kind == Rml::EventId::Mouseout)
		{
			// The Field Size knob shows how far the field plays the source, in the top view and the rear view
			// (p. 857), and the room alone again once the mouse leaves it.
			m_overFieldSize = kind == Rml::EventId::Mouseover && overFieldSize(*target, *m_root.get());
			showDistance();
			return;
		}
		if (kind == Rml::EventId::Mousedown || kind == Rml::EventId::Mouseup || kind == Rml::EventId::Dragend)
		{
			// A knob is turned by dragging it, and the mouse leaves the knob at once: the distance stays while the
			// button is down, for the user to read it, and goes once it is up and the mouse is off the knob.
			m_fieldSizeHeld = kind == Rml::EventId::Mousedown && overFieldSize(*target, *m_root.get());
			showDistance();
			return;
		}
		switch (kind)
		{
		case Rml::EventId::Change:
			if (target->GetTagName() == "panner")
			{
				changePanner(event);
			}
			else if (target->HasAttribute("param"))
			{
				changeControl(*target, event);
			}
			else if (target->HasAttribute("restriction"))
			{
				setRestriction(attribute(*target, "restriction"));
			}
			else if (target->IsClassSet("panner-zone-toggle") && target->HasAttribute("objectzone"))
			{
				toggleObjectZone(attribute(*target, "objectzone"));
			}
			else if (attribute(*target, "id") == "panner-orbit")
			{
				// Orbit Center (p. 826): the source goes to the angle the control shows.
				if (auto* top = dynamic_cast<PannerView*>(m_root->QuerySelector("#panner-top")))
					top->orbit(event.GetParameter<double>("value", 0.0), event.GetParameter<int>("gesture", 0));
			}
			else if (attribute(*target, "id") == "panner-radius")
			{
				// Radius (p. 826): the distance of the source from the center.
				if (auto* top = dynamic_cast<PannerView*>(m_root->QuerySelector("#panner-top")))
					top->radius(
						event.GetParameter<double>("value", 100.0) / 100.0, event.GetParameter<int>("gesture", 0));
			}
			else if (attribute(*target, "control") == "overview")
			{
				const bool on = target->IsClassSet("checked");
				for (const char* id : {"panner-top", "panner-rear"})
					if (Rml::Element* view = m_root->QuerySelector(std::string("#") + id))
					{
						if (on)
							view->SetAttribute("overview", "");
						else
							view->RemoveAttribute("overview");
					}
				fill();
			}
			else if (attribute(*target, "control") == "extended")
			{
				if (m_root)
					m_root->SetClass("extended", target->IsClassSet("checked"));
				fill();
			}
			break;
		case Rml::EventId::Click:
			if (target->HasAttribute("disabled")) // a linked send's
				break;
			if (target->HasAttribute("speaker") && target->IsClassSet("panner-speaker"))
			{
				clickSpeaker(*target, event);
			}
			else if (attribute(*target, "id") == "panner-counter-shot")
			{
				if (auto* top = dynamic_cast<PannerView*>(m_root->QuerySelector("#panner-top")))
					top->counterShot();
			}
			else if (attribute(*target, "id") == "panner-reset")
			{
				// Reset Parameters (p. 816): Alt/Opt-click resets all panner parameters to their defaults.
				if (event.GetParameter("alt_key", false))
					resetPanner();
			}
			break;
		default:
			break;
		}
	}

	void PannerPanel::showDistance()
	{
		if (!m_root)
			return;
		// The mouse on the knob, or the knob's drag, whose mouse leaves the knob while the button is down.
		m_distanceShown = m_overFieldSize || m_fieldSizeHeld;
		const std::string text = m_distanceShown ? m_distanceText : std::string();
		for (const char* id : {"panner-top", "panner-rear"})
			if (auto* view = dynamic_cast<PannerView*>(m_root->QuerySelector(std::string("#") + id)))
				view->setDistance(text);
	}

	void PannerPanel::setRestriction(const std::string& restriction)
	{
		if (!m_root)
			return;
		for (const char* id : {"panner-top", "panner-rear"})
			if (Rml::Element* view = m_root->QuerySelector(std::string("#") + id))
			{
				if (restriction == "none")
					view->RemoveAttribute("restriction");
				else
					view->SetAttribute("restriction", restriction);
			}
		Rml::ElementList buttons;
		m_root->QuerySelectorAll(buttons, "[restriction]");
		for (Rml::Element* button : buttons)
		{
			if (attribute(*button, "restriction") == restriction)
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
		}
	}

	void PannerPanel::changePanner(const Rml::Event& event)
	{
		if (m_source.channel == 0 || m_channelData.is_null())
			return;
		sendPanner(pannerChangeParameters(m_source, event), event.GetParameter("gesture", 0));
	}

	void PannerPanel::changeControl(Rml::Element& control, const Rml::Event& event)
	{
		if (m_source.channel == 0 || m_channelData.is_null() || !m_hasPanner ||
			event.GetParameters().count("value") == 0)
			return;
		const std::string param = attribute(control, "param");
		if (param == "panBypass")
		{
			m_binding.send(
				"channel.set", {{"channel", m_source.channel}, {"panBypass", event.GetParameter("value", false)}});
			return;
		}
		if (param == "surround.speakerSnap")
		{
			m_binding.send("channel.set",
				{{"channel", m_source.channel}, {"surround", {{"speakerSnap", event.GetParameter("value", false)}}}});
			return;
		}
		Json parameters = Json::object();
		if (param == "pan")
		{
			parameters["pan"] = event.GetParameter("value", 0.0);
		}
		else if (param == "surround.objectSize")
		{
			parameters["surround"] = Json{{"objectSize", event.GetParameter("value", 0.0)}};
		}
		else if (param.rfind("surround.", 0) == 0 && pannerField(param.substr(9)) != nullptr)
		{
			parameters["surround"] = Json{{param.substr(9), event.GetParameter("value", 0.0)}};
		}
		else
		{
			return;
		}
		sendPanner(pannerParameters(m_source, std::move(parameters)), event.GetParameter("gesture", 0));
	}

	// A press and its drag are one undo step.
	void PannerPanel::sendPanner(Json parameters, int gesture)
	{
		m_binding.sendStep(gesture, stepKey(), m_strings.text("undo.panInSurround"),
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
			{
				if (!alive.expired())
					m_reads.read(
						[this, alive](const engine::Result& result)
						{
							if (!alive.expired() && result.ok())
							{
								takeChannel(result.value);
								fill();
							}
						});
			});
	}

	void PannerPanel::resetPanner()
	{
		if (m_source.channel == 0 || m_channelData.is_null() || !m_hasPanner)
			return;
		Json surround = Json::object();
		for (const engine::processors::ParameterInfo& info : engine::stripParameters())
			if (engine::isSurroundPan(info.id) && !engine::isSurroundDecoder(info.id))
				surround[engine::findSurroundField(info.id)->key] = info.defaultValue;
		if (!m_source.own()) // a send's panner has no Object Mode
		{
			m_binding.send(
				"channel.set", pannerParameters(m_source, {{"pan", 0.0}, {"surround", std::move(surround)}}));
			return;
		}
		const engine::SurroundPan defaults;
		Json zones = Json::array();
		for (const engine::ObjectZone zone : g_zones)
			if ((defaults.objectZones & static_cast<uint8_t>(zone)) != 0)
				zones.push_back(engine::objectZoneName(zone));
		surround["objectZones"] = std::move(zones);
		surround["speakerSnap"] = defaults.speakerSnap;
		surround["objectSize"] = defaults.objectSize;
		m_binding.send("channel.set", pannerParameters(m_source, {{"pan", 0.0}, {"surround", std::move(surround)}}));
	}

	void PannerPanel::toggleObjectZone(const std::string& zoneName)
	{
		if (m_source.channel == 0 || m_channelData.is_null() || !m_hasPanner)
			return;
		const std::optional<engine::ObjectZone> zone = engine::objectZoneFromName(zoneName);
		if (!zone.has_value())
			return;
		uint8_t mask = stateOf().settings.objectZones;
		if ((mask & static_cast<uint8_t>(*zone)) != 0)
		{
			mask &= static_cast<uint8_t>(~static_cast<uint8_t>(*zone));
			if (mask == 0)
			{
				fill();
				return;
			}
		}
		else
		{
			mask |= static_cast<uint8_t>(*zone);
		}
		Json zones = Json::array();
		for (const engine::ObjectZone each : g_zones)
			if ((mask & static_cast<uint8_t>(each)) != 0)
				zones.push_back(engine::objectZoneName(each));
		sendPanner({{"channel", m_source.channel}, {"surround", {{"objectZones", std::move(zones)}}}}, 0);
	}

	void PannerPanel::clickSpeaker(Rml::Element& button, const Rml::Event& event)
	{
		const Json* states = m_source.own() ? &m_channelData : sendOf(m_channelData, m_source);
		if (m_source.channel == 0 || states == nullptr || states->is_null() || button.HasAttribute("disabled"))
			return;
		const std::string name = attribute(button, "speaker");
		const bool ctrl = event.GetParameter("ctrl_key", false) || event.GetParameter("meta_key", false);
		const bool shift = event.GetParameter("shift_key", false);
		const bool alt = event.GetParameter("alt_key", false);
		Json speakers = speakerClickStates(*states, name, m_destination, ctrl, shift, alt);
		m_binding.send("channel.set", pannerParameters(m_source, {{"speakerStates", std::move(speakers)}}));
	}

	Rml::Element* pannerViewAt(Rml::Element& target)
	{
		return target.GetTagName() == "panner" ? &target : target.Closest("panner"); // Closest starts at the parent
	}

	void registerPannerView(RmlUi& rmlui)
	{
		rmlui.registerElement<PannerView>("panner");
	}
}
