// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pannerview.h"

#include "engine/document/serialize.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>

#include <algorithm>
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

		constexpr std::array<Rml::EventId, 5> g_events = {Rml::EventId::Mousedown, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Mouseup, Rml::EventId::Dblclick};

		bool rearView(const Rml::Element& element)
		{
			return element.GetAttribute<Rml::String>("view", "top") == "rear";
		}

		bool overview(const Rml::Element& element)
		{
			return element.HasAttribute("overview");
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

		// The room's two axes this view shows: x and y (front) from the top, x and z (height) from the rear.
		std::pair<double, double> axes(const Rml::Element& element, const engine::RoomPosition& at)
		{
			return rearView(element) ? std::pair{at.x, at.z} : std::pair{at.x, at.y};
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		std::string stepKey(const std::string& owner, uint64_t channel, const std::string& param)
		{
			return owner + "channel " + std::to_string(channel) + " " + param;
		}

		double normalizedDegrees(double degrees)
		{
			degrees = std::fmod(degrees + 180.0, 360.0);
			if (degrees < 0.0)
				degrees += 360.0;
			return degrees - 180.0;
		}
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

	void PannerView::listen(Rml::Event& event)
	{
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (event.GetParameter("button", 0) == 0 || event.GetParameter("button", 0) == 1)
				press(event);
			break;
		case Rml::EventId::Drag:
			if (m_dragging)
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
		m_handle = widgets::appendPart(*this, "panner-handle");
		m_left = widgets::appendPart(*this, "panner-side left");
		m_right = widgets::appendPart(*this, "panner-side right");
		m_effective = widgets::appendPart(*this, "panner-effective");
		for (const Rml::EventId id : g_events)
			AddEventListener(id, &m_listener);
	}

	PannerView::~PannerView()
	{
		for (const Rml::EventId id : g_events)
			RemoveEventListener(id, &m_listener);
		if (m_gesture != 0) // it went in the middle of a drag
			EngineBinding::gestureEnded(m_gesture);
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
		const std::vector<engine::Speaker>& layout = engine::speakers(m_state.destination);
		for (const engine::Speaker speaker : layout)
		{
			const std::string name = engine::speakerName(speaker);
			Rml::XMLAttributes attributes;
			attributes["speaker"] = name;
			attributes["class"] = "panner-speaker";
			Rml::ElementPtr button = Rml::Factory::InstanceElement(this, "button", "button", attributes);
			button->SetInnerRML(name);
			button->SetAttribute("title", name);
			m_speakers.push_back(AppendChild(std::move(button)));
		}
	}

	Rml::Vector2<double> PannerView::screenOf(double x, double y) const
	{
		// Overview mode zooms out so that handles outside the room stay in the view (p. 825).
		double scale = 1.0;
		if (overview(*this))
		{
			double extent = 1.0;
			const int channels = m_state.stereo ? 2 : 1;
			for (int source = 0; source < channels; ++source)
			{
				const auto [ax, ay] =
					axes(*this, engine::sourcePosition(channels, source, m_state.pan, m_state.settings));
				extent = std::max({extent, std::abs(ax), std::abs(ay)});
			}
			scale = 1.0 / extent;
		}
		return {0.5 + (0.5 * scale * x), 0.5 + (0.5 * scale * y)};
	}

	void PannerView::layout()
	{
		if (m_room == nullptr || m_handle == nullptr)
			return;
		// The room's outline, scaled as the handles are in overview mode.
		const Rml::Vector2<double> corner = screenOf(1.0, 1.0);
		const Rml::Vector2<double> other = screenOf(-1.0, -1.0);
		m_room->SetClass("overview", overview(*this));
		static_cast<Curve*>(m_room)->setPoints(
			{{other.x, other.y}, {corner.x, other.y}, {corner.x, corner.y}, {other.x, corner.y}, {other.x, other.y}});

		const bool rear = rearView(*this);
		const std::vector<engine::Speaker>& layout = engine::speakers(m_state.destination);
		const bool ambisonics = engine::ambisonicsOrder(m_state.destination) > 0;
		for (size_t i = 0; i < m_speakers.size() && i < layout.size(); ++i)
		{
			Rml::Element* button = m_speakers[i];
			const uint8_t flags = m_state.speakers.at(layout[i]);
			button->SetClass("solo", (flags & engine::SpeakerStates::Solo) != 0);
			button->SetClass("muted", (flags & engine::SpeakerStates::Mute) != 0);
			button->SetClass("disabled", (flags & engine::SpeakerStates::Disabled) != 0);
			Rml::Vector2<double> at;
			if (ambisonics) // the components in a row along the bottom, they have no place in the room
			{
				const double last = static_cast<double>(std::max<size_t>(layout.size(), 1) - 1);
				at = {((static_cast<double>(i) / last) * 2.0) - 1.0, -1.0};
			}
			else
			{
				const auto [ax, ay] = axes(*this, engine::speakerPosition(layout[i]));
				at = screenOf(ax, ay);
			}
			button->SetProperty("left", std::to_string(at.x * 100.0) + "%");
			button->SetProperty("top", std::to_string((1.0 - at.y) * 100.0) + "%");
		}

		const int channels = m_state.stereo ? 2 : 1;
		std::vector<CurvePoint> lines;
		bool anyOutside = false;
		for (int source = 0; source < channels; ++source)
		{
			Rml::Element* handle = m_handle;
			if (m_state.stereo)
				handle = source == 0 ? m_left : m_right;
			const engine::RoomPosition at = engine::sourcePosition(channels, source, m_state.pan, m_state.settings);
			const auto [ax, ay] = axes(*this, at);
			const Rml::Vector2<double> where = screenOf(ax, ay);
			handle->SetProperty("left", std::to_string(where.x * 100.0) + "%");
			handle->SetProperty("top", std::to_string((1.0 - where.y) * 100.0) + "%");
			// In the top view the handle's size shows the height, in the rear view how far to the rear it is
			// (pp. 819-820).
			const double size = rear ? 14.0 - (4.0 * at.y) : 10.0 + (8.0 * at.z);
			handle->SetProperty("width", std::to_string(size) + "dp");
			handle->SetProperty("height", std::to_string(size) + "dp");
			handle->SetClass("hidden", false);
			// Outside the room, where it plays on the wall: shown in overview mode with a line to it (p. 825).
			const bool outside = overview(*this) && (std::abs(ax) > 1.0 || std::abs(ay) > 1.0);
			if (outside)
			{
				anyOutside = true;
				const Rml::Vector2<double> effective = screenOf(std::clamp(ax, -1.0, 1.0), std::clamp(ay, -1.0, 1.0));
				lines.push_back({where.x, where.y});
				lines.push_back({effective.x, effective.y});
				if (!m_state.stereo) // the position handle: where it plays, as a gray circle
				{
					m_effective->SetProperty("left", std::to_string(effective.x * 100.0) + "%");
					m_effective->SetProperty("top", std::to_string((1.0 - effective.y) * 100.0) + "%");
				}
			}
		}
		m_handle->SetClass("hidden", m_state.stereo);
		m_left->SetClass("hidden", !m_state.stereo);
		m_right->SetClass("hidden", !m_state.stereo);
		m_effective->SetClass("hidden", !anyOutside || m_state.stereo);
		if (auto* curve = static_cast<Curve*>(m_lines))
			curve->setPoints(std::move(lines));
	}

	Rml::Vector2<double> PannerView::roomAt(const Rml::Event& event)
	{
		const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const double x = static_cast<double>(event.GetParameter("mouse_x", 0.0F) - origin.x) /
			std::max(static_cast<double>(size.x), 1.0);
		const double y = static_cast<double>(event.GetParameter("mouse_y", 0.0F) - origin.y) /
			std::max(static_cast<double>(size.y), 1.0);
		// The room's coordinates, -1 to 1 across and from the rear (or bottom) to the front (or top); the drag
		// clamps them to the room, whose walls the source plays on outside of it.
		return {(2.0 * x) - 1.0, 1.0 - (2.0 * y)};
	}

	void PannerView::press(const Rml::Event& event)
	{
		letGo();
		// A press on a speaker button solos, mutes or disables it (p. 829); it doesn't move the source.
		if (event.GetTargetElement()->HasAttribute("speaker"))
			return;
		m_button = event.GetParameter("button", 0);
		const Rml::Vector2<double> at = roomAt(event);
		m_startMouse = at;
		m_relative = m_button == 1;
		m_dragging = true;
		const bool rear = rearView(*this);
		m_at = {m_state.pan, rear ? m_state.settings.height : m_state.settings.front};
		m_hidden = rear ? m_state.settings.front : m_state.settings.height;
		if (m_button == 1)
			return;
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		if (held("ctrl_key") && held("alt_key") && held("shift_key"))
		{
			// Jump to Positioning Handle (p. 823): the drag moves the source from where it is, wherever the mouse is.
			m_relative = true;
			return;
		}
		// A click anywhere else places the source there (p. 823).
		const double x = std::clamp(at.x, -1.0, 1.0);
		const double y = std::clamp(at.y, -1.0, 1.0);
		if (rear)
			moveTo(x, m_state.settings.front, y, m_state.settings.rotation, 0, true);
		else
			moveTo(x, y, m_state.settings.height, m_state.settings.rotation, 0, true);
		m_at = {m_state.pan, rear ? m_state.settings.height : m_state.settings.front};
	}

	void PannerView::drag(const Rml::Event& event)
	{
		const Rml::Vector2<double> at = roomAt(event);
		const auto held = [&event](const char* key) { return event.GetParameter(key, false); };
		const double rotation = m_state.settings.rotation;
		if (m_button == 1) // a middle-button drag: the height in the top view, the front in the rear view (p. 819)
		{
			const double fine = held("shift_key") ? g_fine : 1.0;
			const double along = std::clamp(m_hidden + ((at.y - m_startMouse.y) * fine), -1.0, 1.0);
			if (rearView(*this))
				moveTo(m_state.pan, along, m_state.settings.height, rotation, 0, true);
			else
				moveTo(m_state.pan, m_state.settings.front, along, rotation, 0, true);
			return;
		}
		double x = m_relative ? m_at.x + (at.x - m_startMouse.x) : at.x;
		double y = m_relative ? m_at.y + (at.y - m_startMouse.y) : at.y;
		// The movement restriction (p. 823): a modifier key while dragging, else the view's restriction attribute.
		auto restriction = GetAttribute<Rml::String>("restriction", "none");
		if (held("ctrl_key") || held("meta_key"))
			restriction = held("shift_key") ? "vertical" : "horizontal";
		else if (held("alt_key"))
			restriction = held("shift_key") ? "antidiagonal" : "diagonal";
		else if (held("shift_key"))
			restriction = "fine";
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
		if (rearView(*this))
			moveTo(x, m_state.settings.front, y, rotation, 0, true);
		else
			moveTo(x, y, m_state.settings.height, rotation, 0, true);
	}

	void PannerView::letGo()
	{
		m_dragging = false;
		m_relative = false;
		m_changed.clear();
		m_externalGesture = 0;
		if (const int gesture = std::exchange(m_gesture, 0); gesture != 0)
			EngineBinding::gestureEnded(gesture);
	}

	void PannerView::moveTo(double pan, double front, double height, double rotation, int gesture, bool held)
	{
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

	PannerPanel::PannerPanel(EngineBinding& binding, ProjectReads& reads, Rml::Element& root)
		: m_binding(binding), m_reads(reads), m_stepOwner(binding.stepOwner("panner")), m_root(root.GetObserverPtr()),
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  m_channel = 0;
				  m_project = engine::Json();
				  fill();
			  }))
	{
		for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
			root.AddEventListener(id, this, true);
		setRestriction("none");
	}

	PannerPanel::~PannerPanel()
	{
		*m_alive = false;
		if (m_root)
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
				m_root->RemoveEventListener(id, this, true);
	}

	void PannerPanel::show(uint64_t channel)
	{
		m_channel = channel;
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					m_project = result.value;
					fill();
				}
			});
	}

	void PannerPanel::update(const engine::Json& project)
	{
		m_project = project;
		fill();
	}

	PannerState PannerPanel::stateOf(const engine::Json& channel) const
	{
		PannerState state;
		if (const auto destination = destinationFormatOf(m_project, channel))
			state.destination = *destination;
		state.stereo = channel.at("format").get<std::string>() == "stereo";
		state.pan = channel.value("pan", 0.0);
		state.settings =
			engine::sectionsFromJson({{"surround", channel.value("surround", engine::Json::object())}}).surround;
		state.speakers = speakerStatesOf(channel);
		return state;
	}

	void PannerPanel::fill()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		// The channels in a local that outlives the uses of the pointer into it: the array the read returns is a
		// temporary, and a pointer into it dies with the loop.
		const engine::Json channels = m_project.value("channels", engine::Json::array());
		const engine::Json* channel = nullptr;
		if (m_channel != 0)
			for (const engine::Json& each : channels)
				if (each.at("id") == m_channel)
					channel = &each;
		const bool has = channel != nullptr && pannerOf(m_project, *channel) == engine::Panner::Surround;
		root.SetClass("no-panner", !has);
		if (!has || channel == nullptr)
			return;
		// While a change waits for the engine, what the controls show stays ahead of it.
		if (m_binding.sending(stepKey(m_stepOwner, m_channel, "panner")))
			return;
		const PannerState state = stateOf(*channel);
		auto* top = dynamic_cast<PannerView*>(root.QuerySelector("#panner-top"));
		auto* rear = dynamic_cast<PannerView*>(root.QuerySelector("#panner-rear"));
		if (top != nullptr)
			top->show(state);
		if (rear != nullptr)
			rear->show(state);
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
		// The Rear View pan area comes with the extended display (p. 819).
		if (const Rml::Element* extended = root.QuerySelector("[control=extended]"))
			root.SetClass("extended", extended->IsClassSet("checked"));
	}

	void PannerPanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root || !m_root->Contains(target))
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Change:
			if (target->GetTagName() == "panner")
			{
				changePanner(event);
			}
			else if (target->HasAttribute("restriction"))
			{
				setRestriction(attribute(*target, "restriction"));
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
			if (target->HasAttribute("speaker") && target->IsClassSet("panner-speaker"))
			{
				clickSpeaker(*target, event);
			}
			else if (attribute(*target, "id") == "panner-counter-shot")
			{
				if (auto* top = dynamic_cast<PannerView*>(m_root->QuerySelector("#panner-top")))
					top->counterShot();
			}
			break;
		default:
			break;
		}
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
		if (m_channel == 0)
			return;
		Json parameters = {{"channel", m_channel}};
		if (event.GetParameters().count("pan") != 0)
			parameters["pan"] = event.GetParameter<double>("pan", 0.0);
		Json surround = Json::object();
		for (const char* axis : {"front", "height", "rotation"})
			if (event.GetParameters().count(axis) != 0)
				surround[axis] = event.GetParameter<double>(axis, 0.0);
		if (!surround.empty())
			parameters["surround"] = std::move(surround);
		// A press and its drag are one undo step.
		const std::string what = stepKey(m_stepOwner, m_channel, "panner");
		m_binding.sendStep(event.GetParameter("gesture", 0), what, "Pan in Surround",
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
			{
				if (!alive.expired())
					m_reads.read(
						[this, alive](const engine::Result& result)
						{
							if (!alive.expired() && result.ok())
							{
								m_project = result.value;
								fill();
							}
						});
			});
	}

	void PannerPanel::clickSpeaker(Rml::Element& button, const Rml::Event& event)
	{
		if (m_channel == 0)
			return;
		const std::string name = attribute(button, "speaker");
		const Json* channel = nullptr;
		// The channels in a local: a pointer into the array the read returns must outlive the loop.
		const Json channels = m_project.value("channels", Json::array());
		for (const Json& each : channels)
			if (each.at("id") == m_channel)
				channel = &each;
		if (channel == nullptr)
			return;
		const Json& states = channel->value("speakerStates", Json::object());
		const Json mine = states.value(name, Json::object());
		bool solo = mine.value("solo", false);
		bool mute = mine.value("mute", false);
		bool disabled = mine.value("disabled", false);
		// p. 829: click solos (Ctrl/Cmd-click solos this one alone), Shift-click mutes, Alt/Opt-click disables.
		const bool ctrl = event.GetParameter("ctrl_key", false) || event.GetParameter("meta_key", false);
		const bool shift = event.GetParameter("shift_key", false);
		const bool alt = event.GetParameter("alt_key", false);
		if (alt)
			disabled = !disabled;
		else if (shift)
			mute = !mute;
		else
			solo = !solo;
		Json speakers = {{name, {{"solo", solo}, {"mute", mute}, {"disabled", disabled}}}};
		if (ctrl && !alt && !shift && solo)
			if (const auto destination = destinationFormatOf(m_project, *channel))
				for (const engine::Speaker speaker : engine::speakers(*destination))
				{
					const std::string other = engine::speakerName(speaker);
					if (other != name)
						speakers[other] = {{"solo", false}};
				}
		m_binding.send("channel.set", {{"channel", m_channel}, {"speakerStates", std::move(speakers)}});
	}

	void registerPannerView(RmlUi& rmlui)
	{
		rmlui.registerElement<PannerView>("panner");
	}
}
