// SPDX-License-Identifier: GPL-3.0-or-later
// The tempo curve, the tempo track's lane in the event display and the tempo track editor (ui/tempotrack.h).
#include "ui/tempotrack.h"
#include "ui/stringtable.h"

#include "platform/log.h"
#include "ui/canvas.h"
#include "ui/signaturetrack.h"
#include "ui/wheel.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		constexpr double g_reach = 5.0;      // dp around a tempo event's point that a click hits
		constexpr double g_dragStart = 2.0;  // dp a press moves before it moves events
		constexpr int g_rampSteps = 16;      // straight pieces that draw a ramp, which is straight in beats
		constexpr double g_boxMargin = 14.0; // dp between the tempo event editor's box and the events in it, whose
											 // reach stays clear of the smart controls
		constexpr double g_editorEdge = 8.0; // dp of the editor's curve area left and right of the project
		constexpr double g_magnet = 8.0;     // dp from which events, markers and the cursor attract, as in the display
		constexpr double g_minGridWidth = 12.0; // dp: adapt to zoom's finest note value is at least this wide
		constexpr double g_minZoom = 0.5;       // seconds that the editor shows at least
		constexpr double g_recordStep = 0.05;   // seconds between the tempo events that a recording adds at least

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		Rml::Element& add(Rml::Element& parent, const char* tag, const char* classes)
		{
			Rml::ElementPtr element = parent.GetOwnerDocument()->CreateElement(tag);
			element->SetClassNames(classes);
			return *parent.AppendChild(std::move(element));
		}

		double rounded(double bpm)
		{
			return std::clamp(std::round(bpm * 1000.0) / 1000.0, time::g_minBpm, time::g_maxBpm);
		}

		time::TempoMap tempoFrom(const Json& points, const time::TempoMap& fallback)
		{
			std::vector<time::TempoPoint> tempo;
			for (const Json& point : points)
				tempo.push_back({point.at("position").get<time::Ticks>(), point.at("bpm").get<double>(),
					point.at("ramp").get<bool>()});
			try
			{
				return time::TempoMap(tempo);
			}
			catch (const std::invalid_argument&)
			{
				return fallback;
			}
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		// The editor's buttons [tempo-tool] name their tools.
		const char* toolName(TempoTool tool)
		{
			switch (tool)
			{
			case TempoTool::Draw:
				return "draw";
			case TempoTool::Erase:
				return "erase";
			case TempoTool::Zoom:
				return "zoom";
			case TempoTool::Select:
				break;
			}
			return "select";
		}

		void setChecked(Rml::Element& element, bool checked)
		{
			if (checked == element.HasAttribute("checked"))
				return;
			if (checked)
				element.SetAttribute("checked", "");
			else
				element.RemoveAttribute("checked");
		}

		void setEnabled(Rml::Element& element, bool enabled)
		{
			if (enabled != element.HasAttribute("disabled"))
				return;
			if (enabled)
				element.RemoveAttribute("disabled");
			else
				element.SetAttribute("disabled", "");
		}

		std::optional<double> optionalNumber(const Json& object, const char* key)
		{
			const auto found = object.find(key);
			return found != object.end() && found->is_number() ? std::optional<double>(found->get<double>())
															   : std::nullopt;
		}

		// The tempo event editor's smart controls (reference manual p. 1450) by their handles, and what they do with
		// Alt (Opt).
		struct SmartControl
		{
			const char* handle;
			const char* classes;
			EventDisplay::EditorControl control;
			EventDisplay::EditorControl withAlt;
		};
		using Control = EventDisplay::EditorControl;
		// The corners and the middle after the borders, so that a press there hits them.
		constexpr std::array<SmartControl, 6> g_smartControls = {{
			{"moveVertically", "smart-handle edge-top", Control::MoveVertically, Control::MoveVertically},
			{"stretch", "smart-handle edge-bottom", Control::Stretch, Control::Stretch},
			{"scaleCenter", "smart-handle edge-right", Control::ScaleAbsoluteCenter, Control::ScaleRelativeCenter},
			{"tiltLeft", "smart-handle corner-left", Control::TiltLeft, Control::CompressLeft},
			{"scaleVertically", "smart-handle corner-top", Control::ScaleVertically, Control::ScaleVertically},
			{"tiltRight", "smart-handle corner-right", Control::TiltRight, Control::CompressRight},
		}};
	}

	ProjectTempo readTempo(const Json& project)
	{
		ProjectTempo result;
		result.time = projectTime(project);
		result.tempo = result.time.tempo;
		result.active = project.value("tempoTrackActive", false);
		result.fixed = project.value("fixedTempo", 120.0);
		result.tempoTrack = tempoFrom(project.value("tempoTrack", project.at("tempo")), result.tempo);
		result.length = project.value("length", 600.0);
		const Json limits = project.value("tempoLimits", Json::object());
		result.lowerLimit = optionalNumber(limits, "lower");
		result.upperLimit = optionalNumber(limits, "upper");
		result.lowerText = tempoLimitText(project, "lower");
		result.upperText = tempoLimitText(project, "upper");
		for (const Json& track : project.at("tracks"))
			if (track.at("type") == "tempo")
				result.track = track.at("id").get<uint64_t>();
		return result;
	}

	std::pair<double, double> visibleTempo(const ProjectTempo& tempo)
	{
		double slowest = tempo.active ? time::g_maxBpm : tempo.fixed;
		double fastest = tempo.active ? time::g_minBpm : tempo.fixed;
		for (const time::TempoPoint& point : tempo.tempoTrack.points())
		{
			slowest = std::min(slowest, point.bpm);
			fastest = std::max(fastest, point.bpm);
		}
		double lower = tempo.lowerLimit.value_or(std::max(0.0, (std::floor(slowest / 10.0) * 10.0) - 20.0));
		const double upper =
			tempo.upperLimit.value_or(std::max(lower + 40.0, (std::ceil(fastest / 10.0) * 10.0) + 20.0));
		if (!tempo.lowerLimit && upper - lower < 40.0) // an upper limit below the events
			lower = std::max(0.0, upper - 40.0);
		return {lower, upper};
	}

	double currentTempo(const TimeContext& context, int64_t cursor)
	{
		const double seconds = static_cast<double>(std::max<int64_t>(cursor, 0)) / context.sampleRate;
		return context.tempo.bpmAt(context.tempo.toTicks(seconds));
	}

	std::pair<std::string, Json> currentTempoCommand(
		const TimeContext& context, bool tempoTrackActive, int64_t cursor, double bpm)
	{
		if (!tempoTrackActive)
			return {"project.set", {{"tempo", rounded(bpm)}}};
		const double seconds = static_cast<double>(std::max<int64_t>(cursor, 0)) / context.sampleRate;
		const time::Ticks at = context.tempo.toTicks(seconds);
		time::Ticks position = 0;
		for (const time::TempoPoint& point : context.tempo.points())
			if (point.position <= at)
				position = point.position;
		return {"tempo.set", {{"events", {{{"position", position}, {"bpm", rounded(bpm)}}}}}};
	}

	std::string tempoText(double bpm)
	{
		std::ostringstream text;
		text << std::fixed << std::setprecision(3) << bpm;
		return text.str();
	}

	std::string tempoLimitText(const Json& project, const char* limit)
	{
		std::ostringstream text;
		if (const auto bpm = optionalNumber(project.value("tempoLimits", Json::object()), limit))
			text << *bpm;
		return text.str();
	}

	std::optional<Json> tempoLimitParameters(const char* limit, const std::string& typed)
	{
		Json parameters = Json::object();
		parameters[limit] = nullptr; // as the events need
		if (typed.find_first_not_of(" \t") == std::string::npos)
			return parameters;
		char* end = nullptr;
		const double bpm = std::strtod(typed.c_str(), &end);
		if (end == typed.c_str() || !std::isfinite(bpm))
			return std::nullopt;
		parameters[limit] = bpm;
		return parameters;
	}

	// The curve.

	TempoCurve::TempoCurve(EngineBinding& binding, const StringTable& strings, Rml::Element& parent)
		: m_binding(binding), m_strings(strings)
	{
		Rml::Element& element = add(parent, "div", "tempo-curve");
		m_element = element.GetObserverPtr();
		m_line = dynamic_cast<Curve*>(&add(element, "curve", "tempo-line"));
		m_fixed = dynamic_cast<Curve*>(&add(element, "curve", "tempo-line fixed-tempo"));
		if (m_line == nullptr || m_fixed == nullptr)
			throw std::logic_error("<curve> isn't registered (ui::registerCanvas)");
		m_points = &add(element, "div", "tempo-points");
		m_rectangle = &add(element, "div", "tool-rectangle");
		m_editor = &add(element, "div", "controller-event-editor");
		for (const SmartControl& control : g_smartControls)
			add(*m_editor, "div", control.classes).SetAttribute("smart", control.handle);
		element.AddEventListener(Rml::EventId::Mousedown, this);
		show();
	}

	TempoCurve::~TempoCurve()
	{
		if (!alive())
			return;
		m_element->RemoveEventListener(Rml::EventId::Mousedown, this);
		if (Rml::ElementDocument* document = m_element->GetOwnerDocument())
		{
			document->RemoveEventListener(Rml::EventId::Mousemove, this);
			document->RemoveEventListener(Rml::EventId::Mouseup, this);
		}
	}

	void TempoCurve::setTempo(ProjectTempo tempo)
	{
		m_tempo = std::move(tempo);
		m_preview.reset(); // a drag that goes on shows it again with the next move
		// Events that went are no longer selected.
		const std::vector<time::TempoPoint>& points = m_tempo.tempoTrack.points();
		m_selection.erase(std::remove_if(m_selection.begin(), m_selection.end(),
							  [&points](int64_t position)
							  {
								  return std::none_of(points.begin(), points.end(),
									  [position](const time::TempoPoint& point) { return point.position == position; });
							  }),
			m_selection.end());
		show();
	}

	void TempoCurve::setView(double start, double scale)
	{
		m_start = start;
		m_scale = scale > 0.0 ? scale : 0.01;
		place();
	}

	void TempoCurve::setSelection(std::vector<int64_t> positions)
	{
		m_selection = std::move(positions);
		show();
	}

	void TempoCurve::select(std::vector<int64_t> positions)
	{
		if (positions == m_selection)
			return;
		setSelection(std::move(positions));
		if (m_onSelect)
			m_onSelect();
	}

	void TempoCurve::selectAll()
	{
		std::vector<int64_t> positions;
		for (const time::TempoPoint& point : m_tempo.tempoTrack.points())
			positions.push_back(point.position);
		select(std::move(positions));
	}

	bool TempoCurve::removeSelected()
	{
		Json positions = Json::array();
		for (const int64_t position : m_selection)
			if (position != 0)
				positions.push_back(position);
		if (!positions.empty())
			send("tempo.remove", {{"positions", positions}});
		return !m_selection.empty();
	}

	void TempoCurve::send(const char* command, Json parameters, std::function<void()> done)
	{
		m_binding.send(command, std::move(parameters),
			[this, done = std::move(done), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
				{
					if (done)
						done();
					return;
				}
				if (std::exchange(m_preview, std::nullopt))
					show(); // the events are where they were
				if (m_onRefusal)
					m_onRefusal(result.error);
			});
	}

	float TempoCurve::ratio() const
	{
		const Rml::Context* context = alive() ? m_element->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	double TempoCurve::height() const
	{
		return alive() ? m_element->GetClientHeight() / ratio() : 0.0;
	}

	void TempoCurve::show()
	{
		if (!alive())
			return;
		m_element->SetClass("inactive", !m_tempo.active);
		const auto [lower, upper] = visibleTempo(m_tempo);
		const auto value = [lower = lower, upper = upper](double bpm) { return (bpm - lower) / (upper - lower); };
		// The tempo track's events where the project plays them, or where a drag takes them: a ramp in straight pieces,
		// a jump as a step.
		std::vector<time::TempoPoint> points = m_preview ? *m_preview : m_tempo.tempoTrack.points();
		std::sort(points.begin(), points.end(),
			[](const time::TempoPoint& a, const time::TempoPoint& b) { return a.position < b.position; });
		std::vector<CurvePoint> curve;
		for (size_t i = 0; i < points.size(); ++i)
		{
			const time::TempoPoint& point = points[i];
			const bool ramp = i + 1 < points.size() && points[i + 1].ramp;
			curve.push_back({m_tempo.tempo.toSeconds(point.position), value(point.bpm),
				ramp ? engine::AutomationShape::Linear : engine::AutomationShape::Step, 0.0});
			if (!ramp)
				continue;
			const time::TempoPoint& next = points[i + 1];
			for (int step = 1; step < g_rampSteps; ++step)
			{
				const double part = static_cast<double>(step) / g_rampSteps;
				const auto at =
					point.position + std::llround(static_cast<double>(next.position - point.position) * part);
				curve.push_back({m_tempo.tempo.toSeconds(at), value(point.bpm + ((next.bpm - point.bpm) * part)),
					engine::AutomationShape::Linear, 0.0});
			}
		}
		m_line->setPoints(std::move(curve));
		// The fixed tempo, a horizontal line, in fixed tempo mode.
		std::vector<CurvePoint> fixed;
		if (!m_tempo.active)
			fixed.push_back({0.0, value(m_tempo.fixed), engine::AutomationShape::Step, 0.0});
		m_fixed->setPoints(std::move(fixed));

		std::string rml;
		for (const time::TempoPoint& point : m_tempo.tempoTrack.points())
			rml += R"(<div class="tempo-point)" + std::string(point.ramp ? " ramp" : "") + R"(" position=")" +
				std::to_string(point.position) + R"("/>)";
		// The same points keep their elements, so that a click that selects one still ends on it.
		if (attribute(*m_points, "points") != rml)
		{
			m_points->SetAttribute("points", rml);
			m_points->SetInnerRML(rml);
		}
		for (int i = 0; i < m_points->GetNumChildren(); ++i)
		{
			Rml::Element* handle = m_points->GetChild(i);
			const auto position = handle->GetAttribute<int64_t>("position", -1);
			handle->SetClass("selected", selected(position));
		}
		place();
	}

	void TempoCurve::place()
	{
		if (!alive())
			return;
		for (Curve* line : {m_line, m_fixed})
		{
			line->SetAttribute("start", m_start);
			line->SetAttribute("scale", m_scale);
		}
		const auto [lower, upper] = visibleTempo(m_tempo);
		const std::vector<time::TempoPoint>& points = m_preview ? *m_preview : m_tempo.tempoTrack.points();
		for (int i = 0; i < m_points->GetNumChildren() && static_cast<size_t>(i) < points.size(); ++i)
		{
			Rml::Element* handle = m_points->GetChild(i);
			const time::TempoPoint& point = points[static_cast<size_t>(i)];
			const Rml::Property left = dp((m_tempo.tempo.toSeconds(point.position) - m_start) / m_scale);
			handle->SetProperty(Rml::PropertyId::Left, left);
			// From the top, as a share of the height, which may not be laid out yet; at the edge beyond the visible
			// tempos.
			const double share = std::clamp((upper - point.bpm) / (upper - lower), 0.0, 1.0);
			handle->SetProperty(
				Rml::PropertyId::Top, Rml::Property(static_cast<float>(100.0 * share), Rml::Unit::PERCENT));
		}
		placeEditor(points);
	}

	bool TempoCurve::selected(int64_t position) const
	{
		return std::find(m_selection.begin(), m_selection.end(), position) != m_selection.end();
	}

	void TempoCurve::placeEditor(const std::vector<time::TempoPoint>& points)
	{
		// The first and last selected event and the slowest and fastest one.
		int64_t first = 0;
		int64_t last = 0;
		double low = 0.0;
		double high = 0.0;
		int count = 0;
		const std::vector<time::TempoPoint>& events = m_tempo.tempoTrack.points();
		for (size_t i = 0; i < events.size() && i < points.size(); ++i)
		{
			if (!selected(events[i].position))
				continue;
			const time::TempoPoint& point = points[i];
			first = count == 0 ? point.position : std::min(first, point.position);
			last = count == 0 ? point.position : std::max(last, point.position);
			low = count == 0 ? point.bpm : std::min(low, point.bpm);
			high = count == 0 ? point.bpm : std::max(high, point.bpm);
			++count;
		}
		// The box is in dp, so it is placed again once the curve is laid out with another height.
		if (count < 2)
			m_heightWatch.reset();
		else if (!m_heightWatch)
			m_heightWatch =
				m_binding.watch<double>(m_element.get(), [this] { return height(); }, [this](double) { place(); });
		// Not while a rectangle still selects.
		const double whole = height();
		const bool open = count >= 2 && whole > 0.0 && (!m_drag || m_drag->onEvent || m_drag->smart);
		m_editor->SetClass("open", open);
		if (!open)
			return;
		const auto [lower, upper] = visibleTempo(m_tempo);
		const auto y = [&, lower = lower, upper = upper](double bpm)
		{ return whole * std::clamp((upper - bpm) / (upper - lower), 0.0, 1.0); };
		const auto x = [this](int64_t position) { return (m_tempo.tempo.toSeconds(position) - m_start) / m_scale; };
		const double top = std::max(0.0, y(high) - g_boxMargin);
		const double left = std::max(x(0), x(first) - g_boxMargin); // nothing shows before the project start
		m_editor->SetProperty(Rml::PropertyId::Left, dp(left));
		m_editor->SetProperty(Rml::PropertyId::Top, dp(top));
		m_editor->SetProperty(Rml::PropertyId::Width, dp(x(last) + g_boxMargin - left));
		m_editor->SetProperty(Rml::PropertyId::Height, dp(std::min(whole, y(low) + g_boxMargin) - top));
	}

	std::optional<int64_t> TempoCurve::hit(Rml::Vector2f mouse) const
	{
		const float reach = static_cast<float>(g_reach) * ratio();
		for (int i = 0; i < m_points->GetNumChildren(); ++i)
		{
			Rml::Element* handle = m_points->GetChild(i);
			const Rml::Vector2f centre = handle->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(handle->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			if (std::abs(centre.x - mouse.x) <= reach && std::abs(centre.y - mouse.y) <= reach)
				return handle->GetAttribute<int64_t>("position", 0);
		}
		return std::nullopt;
	}

	void TempoCurve::ProcessEvent(Rml::Event& event)
	{
		if (!alive())
			return;
		if (event == Rml::EventId::Mousemove)
		{
			move(event);
			return;
		}
		if (event == Rml::EventId::Mouseup)
		{
			release(event);
			return;
		}
		if (event == Rml::EventId::Mousedown && event.GetParameter<int>("button", 0) == 0)
		{
			press(event);
			event.StopPropagation(); // the event display around it doesn't select or draw
		}
	}

	void TempoCurve::press(Rml::Event& event)
	{
		if (m_drag)
			m_preview.reset(); // a press that never saw its mouse button go up
		endDrag();
		const Rml::Vector2f mouse = {
			event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F)};
		const TempoTool tool = m_tool ? m_tool() : TempoTool::Select;
		const bool alt = event.GetParameter<int>("alt_key", 0) != 0;
		if (tool == TempoTool::Zoom)
		{
			if (m_onZoom)
				m_onZoom(mouse, alt);
			return;
		}
		const std::optional<int64_t> on = hit(mouse);
		if (tool == TempoTool::Erase)
		{
			if (on && *on != 0)
				send("tempo.remove", {{"positions", {*on}}});
			return;
		}
		Drag drag;
		drag.from = mouse;
		drag.range = visibleTempo(m_tempo);
		if (tool == TempoTool::Draw)
		{
			// A drag draws several events along its path; a click without movement still adds one (p. 1452).
			select({});
			drag.draw = true;
			drag.drawn.push_back(drawnAt(mouse));
			m_drag = std::move(drag);
			if (Rml::ElementDocument* document = m_element->GetOwnerDocument())
			{
				document->AddEventListener(Rml::EventId::Mousemove, this);
				document->AddEventListener(Rml::EventId::Mouseup, this);
			}
			return;
		}
		// The select tool, as on automation tracks: Ctrl or Shift adds to the selection.
		const bool adds = event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0 ||
			event.GetParameter<int>("shift_key", 0) != 0;
		const Rml::Element* target = event.GetTargetElement();
		const std::string handle = target != nullptr ? attribute(*target, "smart") : "";
		if (!on)
			for (const SmartControl& control : g_smartControls)
				if (handle == control.handle)
					drag.smart = alt ? control.withAlt : control.control;
		if (on)
		{
			// A press selects the event, and a drag moves the selected ones.
			std::vector<int64_t> selection = m_selection;
			const bool selected = std::find(selection.begin(), selection.end(), *on) != selection.end();
			if (adds && selected)
				drag.toggled = on;
			else if (adds)
				selection.push_back(*on);
			else if (!selected)
				selection = {*on};
			select(std::move(selection));
			drag.onEvent = true;
			drag.pressed = *on;
		}
		else if (adds)
		{
			drag.base = m_selection;
		}
		m_drag = std::move(drag);
		if (Rml::ElementDocument* document = m_element->GetOwnerDocument())
		{
			document->AddEventListener(Rml::EventId::Mousemove, this);
			document->AddEventListener(Rml::EventId::Mouseup, this);
		}
	}

	void TempoCurve::move(Rml::Event& event)
	{
		if (!m_drag)
			return;
		const Rml::Vector2f mouse = {
			event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F)};
		const Rml::Vector2f from = m_drag->from;
		if (std::abs(mouse.x - from.x) / ratio() >= g_dragStart || std::abs(mouse.y - from.y) / ratio() >= g_dragStart)
			m_drag->moved = true;
		if (m_drag->draw)
		{
			if (m_drag->moved)
				m_drag->drawn.push_back(drawnAt(mouse));
			return;
		}
		if (!m_drag->moved)
			return;
		if (m_drag->onEvent || m_drag->smart)
		{
			m_preview = dragged(*m_drag, mouse);
			show();
			return;
		}
		// A rectangle selects the events in it.
		const Rml::Vector2f low = {std::min(from.x, mouse.x), std::min(from.y, mouse.y)};
		const Rml::Vector2f high = {std::max(from.x, mouse.x), std::max(from.y, mouse.y)};
		const Rml::Vector2f offset = m_element->GetAbsoluteOffset(Rml::BoxArea::Content);
		m_rectangle->SetClass("shown", true);
		m_rectangle->SetProperty(Rml::PropertyId::Left, dp((low.x - offset.x) / ratio()));
		m_rectangle->SetProperty(Rml::PropertyId::Top, dp((low.y - offset.y) / ratio()));
		m_rectangle->SetProperty(Rml::PropertyId::Width, dp((high.x - low.x) / ratio()));
		m_rectangle->SetProperty(Rml::PropertyId::Height, dp((high.y - low.y) / ratio()));
		std::vector<int64_t> selection = m_drag->base;
		for (int i = 0; i < m_points->GetNumChildren(); ++i)
		{
			Rml::Element* handle = m_points->GetChild(i);
			const Rml::Vector2f centre = handle->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(handle->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			const auto position = handle->GetAttribute<int64_t>("position", 0);
			if (centre.x >= low.x && centre.x <= high.x && centre.y >= low.y && centre.y <= high.y &&
				std::find(selection.begin(), selection.end(), position) == selection.end())
				selection.push_back(position);
		}
		std::sort(selection.begin(), selection.end());
		select(std::move(selection));
	}

	void TempoCurve::endDrag()
	{
		if (Rml::ElementDocument* document = m_element->GetOwnerDocument())
		{
			document->RemoveEventListener(Rml::EventId::Mousemove, this);
			document->RemoveEventListener(Rml::EventId::Mouseup, this);
		}
		m_rectangle->SetClass("shown", false);
		if (std::exchange(m_drag, std::nullopt))
			place(); // the tempo event editor around what a rectangle selected
	}

	TempoCurve::DrawnPoint TempoCurve::drawnAt(Rml::Vector2f mouse) const
	{
		// The time and tempo where the mouse is.
		const Rml::Vector2f offset = m_element->GetAbsoluteOffset(Rml::BoxArea::Content);
		const double x = (mouse.x - offset.x) / ratio();
		const double y = (mouse.y - offset.y) / ratio();
		const auto [lower, upper] = visibleTempo(m_tempo);
		const double seconds = std::max(0.0, m_start + (x * m_scale));
		const double snappedSeconds = std::max(0.0, snapped(seconds, std::nullopt, false));
		const double bpm = rounded(upper - ((upper - lower) * y / std::max(height(), 1.0)));
		return {snappedSeconds, bpm};
	}

	void TempoCurve::addAt(Rml::Vector2f mouse)
	{
		const DrawnPoint point = drawnAt(mouse);
		select({});
		send("tempo.add", {{"position", m_tempo.tempo.toTicks(point.seconds)}, {"bpm", point.bpm}});
	}

	void TempoCurve::addStroke(const std::vector<DrawnPoint>& drawn)
	{
		std::map<int64_t, double> events;
		for (const DrawnPoint& point : drawn)
			events[m_tempo.tempo.toTicks(point.seconds)] = point.bpm;
		if (events.empty())
			return;
		Json commands = Json::array();
		for (const auto& [position, bpm] : events)
			commands.push_back({{"command", "tempo.add"}, {"parameters", {{"position", position}, {"bpm", bpm}}}});
		send("history.transaction",
			{{"description", m_strings.text("undo.drawTempoCurve")}, {"commands", std::move(commands)}});
	}

	double TempoCurve::snapped(double seconds, std::optional<double> from, bool moving) const
	{
		if (!m_snap)
			return seconds;
		std::vector<time::Samples> magnets;
		for (const time::TempoPoint& point : m_tempo.tempoTrack.points())
		{
			if (moving && std::find(m_selection.begin(), m_selection.end(), point.position) != m_selection.end())
				continue;
			magnets.push_back(
				time::toSamples({time::TimeBase::Musical, point.position}, m_tempo.tempo, m_tempo.time.sampleRate));
		}
		return m_snap(seconds, from, magnets);
	}

	void TempoCurve::release(Rml::Event& event)
	{
		const std::optional<Drag> drag = m_drag;
		endDrag();
		if (!drag)
			return;
		const Rml::Vector2f mouse = {
			event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F)};
		const double dx = (mouse.x - drag->from.x) / ratio();
		const double dy = (mouse.y - drag->from.y) / ratio();
		const bool dragged = drag->moved || std::abs(dx) >= g_dragStart || std::abs(dy) >= g_dragStart;
		if (drag->draw)
		{
			if (!dragged)
			{
				addAt(drag->from);
			}
			else
			{
				std::vector<DrawnPoint> drawn = drag->drawn;
				const DrawnPoint last = drawnAt(mouse);
				if (drawn.empty() || drawn.back().seconds != last.seconds || drawn.back().bpm != last.bpm)
					drawn.push_back(last);
				addStroke(drawn);
			}
			return;
		}
		if (!drag->onEvent && !drag->smart)
		{
			// A click without a rectangle adds a tempo event there.
			if (!dragged)
				addAt(drag->from);
			return;
		}
		if (!dragged)
		{
			// A selected event clicked with Ctrl or Shift goes out of the selection.
			if (drag->toggled)
			{
				std::vector<int64_t> selection = m_selection;
				selection.erase(std::remove(selection.begin(), selection.end(), *drag->toggled), selection.end());
				select(std::move(selection));
			}
			return;
		}
		const std::vector<time::TempoPoint> changedPoints = this->dragged(*drag, mouse);
		m_preview = changedPoints;
		show(); // until the project's tempo is read again
		Json events = Json::array();
		std::vector<int64_t> to;
		const std::vector<time::TempoPoint>& points = m_tempo.tempoTrack.points();
		for (size_t i = 0; i < points.size(); ++i)
		{
			if (!selected(points[i].position))
				continue;
			const time::TempoPoint& changed = changedPoints[i];
			Json change = {{"position", points[i].position}, {"bpm", changed.bpm}};
			if (changed.position != points[i].position)
				change["to"] = changed.position;
			events.push_back(std::move(change));
			to.push_back(changed.position);
		}
		send("tempo.set", {{"events", events}}, [this, to] { select(to); });
	}

	std::vector<time::TempoPoint> TempoCurve::dragged(const Drag& drag, Rml::Vector2f mouse) const
	{
		const double dx = (mouse.x - drag.from.x) / ratio();
		const double dy = (mouse.y - drag.from.y) / ratio();
		const double dv = -dy * (drag.range.second - drag.range.first) / std::max(height(), 1.0);
		return drag.smart ? reshaped(drag, *drag.smart, dx, dv) : moved(drag, dx, dv);
	}

	std::vector<time::TempoPoint> TempoCurve::moved(const Drag& drag, double dx, double dv) const
	{
		// Horizontally by time, vertically by tempo; the first event stays at the project start. Snapping applies
		// to the horizontal position of the pressed event, or the first selected event that can move, keeping the
		// others' distance to it.
		std::vector<time::TempoPoint> points = m_tempo.tempoTrack.points();
		int64_t anchor = 0;
		if (drag.pressed != 0 && selected(drag.pressed))
			anchor = drag.pressed;
		else
			for (const time::TempoPoint& point : points)
				if (anchor == 0 && point.position != 0 && selected(point.position))
					anchor = point.position;
		double deltaSeconds = dx * m_scale;
		if (anchor != 0)
		{
			const double from = m_tempo.tempo.toSeconds(anchor);
			deltaSeconds = snapped(from + deltaSeconds, from, true) - from;
		}
		for (time::TempoPoint& point : points)
		{
			if (!selected(point.position))
				continue;
			point.bpm = rounded(point.bpm + dv);
			if (point.position != 0)
				point.position =
					std::max<int64_t>(1, m_tempo.tempo.toTicks(m_tempo.tempo.toSeconds(point.position) + deltaSeconds));
		}
		return points;
	}

	std::vector<time::TempoPoint> TempoCurve::reshaped(
		const Drag& drag, EventDisplay::EditorControl control, double dx, double dv) const
	{
		std::vector<time::TempoPoint> points = m_tempo.tempoTrack.points();
		std::vector<time::TempoPoint*> events;
		for (time::TempoPoint& point : points)
			if (selected(point.position))
				events.push_back(&point);
		if (events.empty())
			return points;
		const auto [low, high] = std::minmax_element(events.begin(), events.end(),
			[](const time::TempoPoint* a, const time::TempoPoint* b) { return a->bpm < b->bpm; });
		// In time the controls work in ticks, so that the events keep their proportions in beats. The first or the last
		// event goes with the mouse, snapped.
		const bool left = control == Control::CompressLeft;
		const int64_t first = events.front()->position;
		const int64_t last = events.back()->position;
		const double edge = m_tempo.tempo.toSeconds(left ? first : last);
		int64_t dt = 0;
		if (left || control == Control::CompressRight || control == Control::Stretch)
			dt = m_tempo.tempo.toTicks(std::max(0.0, snapped(edge + (dx * m_scale), edge, true))) -
				(left ? first : last);
		const EventDisplay::Reshape reshape = {control, static_cast<double>(first), static_cast<double>(last),
			(*low)->bpm, (*high)->bpm, static_cast<double>(dt), dv, (drag.range.first + drag.range.second) / 2.0};
		int64_t before = -1;
		for (time::TempoPoint* event : events)
		{
			const auto [position, bpm] =
				EventDisplay::reshaped(reshape, static_cast<double>(event->position), event->bpm);
			event->bpm = rounded(bpm);
			// The first event of the project stays at its start, and no two events share a position.
			if (event->position != 0)
				event->position = std::max<int64_t>({1, before + 1, std::llround(position)});
			before = event->position;
		}
		return points;
	}

	// The lane.

	TempoLane::TempoLane(EventDisplay& display, EngineBinding& binding)
		: m_display(display), m_binding(binding), m_curve(binding, display.strings(), display.eventArea())
	{
		m_curve.setSnap([this](double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets)
			{ return m_display.snapped(seconds, from, magnets); });
		m_curve.setTool(
			[this]
			{
				switch (m_display.tool())
				{
				case Tool::Draw:
				case Tool::Line:
					return TempoTool::Draw;
				case Tool::Erase:
					return TempoTool::Erase;
				default:
					return TempoTool::Select;
				}
			});
		display.onViewChanged(
			[this, alive = std::weak_ptr<bool>(m_alive)]
			{
				if (!alive.expired())
					place();
			});
		// Not after a step that changed only channels or a bus's volume, which it doesn't show (#1881).
		for (const char* event : {"history.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event,
				[this](const engine::Event& changed)
				{
					if (changed.name == "project.reset")
						m_curve.setSelection({}); // the new project may have events there too (#2960)
					if (!changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
						requestProject();
				}));
		m_subscriptions.push_back(
			m_binding.on("tempo.limitsChanged", [this](const engine::Event& /*event*/) { requestProject(); }));
		requestProject();
	}

	// ponytail: reads the whole project after every change, as the markers do.
	void TempoLane::requestProject()
	{
		if (m_loading)
		{
			m_stale = true;
			return;
		}
		m_loading = true;
		m_binding.projectReads().read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				if (result.ok())
				{
					m_curve.setTempo(readTempo(result.value));
					place();
				}
				if (std::exchange(m_stale, false))
					requestProject();
			});
	}

	void TempoLane::place()
	{
		Rml::Element* element = m_curve.element();
		if (element == nullptr)
			return;
		const TimelineView& view = m_display.view();
		const std::vector<uint64_t>& tracks = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		const auto lane = std::find(tracks.begin(), tracks.end(), m_curve.tempo().track);
		const bool shown = m_curve.tempo().track != 0 && lane != tracks.end();
		element->SetClass("hidden", !shown);
		if (!shown)
		{
			// Nobody can see them, so Delete doesn't remove them.
			if (!m_curve.selection().empty())
				m_curve.setSelection({});
			return;
		}
		const auto index = static_cast<size_t>(lane - tracks.begin());
		element->SetProperty(Rml::PropertyId::Top, dp(tops[index] - view.top));
		element->SetProperty(Rml::PropertyId::Height, dp(tops[index + 1] - tops[index]));
		m_curve.setView(view.start, view.scale);
	}

	// The editor.

	TempoEditor::TempoEditor(
		engine::Engine& engine, EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document)
		: m_engine(engine), m_binding(binding), m_strings(strings), m_document(document.GetObserverPtr()),
		  m_autoScroll(binding, g_editorAutoScrollKey,
			  [this]
			  {
				  showAutoScroll();
				  followCursor();
			  })
	{
		if (Rml::Element* area = document.GetElementById("tempo-curve-area"))
		{
			m_curve = std::make_unique<TempoCurve>(binding, m_strings, *area);
			m_curve->setSnap(
				[this](double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets)
				{ return snapped(seconds, from, magnets); });
			m_curve->setTool([this] { return m_tool; });
			m_curve->onSelect(
				[this]
				{
					// The info line shows a tempo or a time signature event.
					if (m_signatures && !m_curve->selection().empty())
						m_signatures->setSelection({});
					show();
				});
			m_curve->onRefusal([this](const std::string& error) { refused(error); });
			m_curve->onZoom([this](Rml::Vector2f mouse, bool out) { zoomAt(mouse.x, out ? 2.0 : 0.5); });
		}
		if (Rml::Element* area = document.GetElementById("signature-area"))
		{
			m_signatures = std::make_unique<SignatureRow>(binding, m_strings, *area);
			m_signatures->setTool([this] { return m_tool; });
			// A move or a signature the engine refuses says why, as in the project window (#729).
			m_signatures->onRefusal([this](const std::string& error) { refused(error); });
			m_signatures->onSelect(
				[this]
				{
					if (m_curve && !m_signatures->selection().empty())
						m_curve->setSelection({});
					show();
				});
		}
		for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown,
				 Rml::EventId::Mousedown, Rml::EventId::Mousescroll})
			document.AddEventListener(id, this, id == Rml::EventId::Mousedown); // the curve ends its presses
		// The window's resize event comes before the layout, so the width laid out is watched.
		m_subscriptions.push_back(
			m_binding.watch<double>(&document, [this] { return areaWidth(); }, [this](double) { place(); }));
		// Not after a step that changed only channels or a bus's volume, which it doesn't show (#1881).
		for (const char* event : {"history.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event,
				[this](const engine::Event& changed)
				{
					if (changed.name == "project.reset") // the new project may have events there too (#2960)
					{
						if (m_curve)
							m_curve->setSelection({});
						if (m_signatures)
							m_signatures->setSelection({});
					}
					if (!changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
						requestProject();
				}));
		m_subscriptions.push_back(
			m_binding.on("tempo.limitsChanged", [this](const engine::Event& /*event*/) { requestProject(); }));
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [this](const engine::Event& event) { followTransport(event.data); }));
		m_subscriptions.push_back(m_binding.on("snap.changed",
			[this](const engine::Event& event) { m_snap = engine::snapSettingsFrom(event.data, m_snap); }));
		m_subscriptions.push_back(m_binding.on("quantize.changed", [this](const engine::Event& event)
			{ m_quantize = engine::midi::quantizeSettingsFromJson(event.data.at("settings")); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto type = values.find("editing.tempoType"); type != values.end() && type->is_string())
				{
					m_type = type->get<std::string>();
					show();
				}
			}));
		m_binding.send("settings.get", {{"key", "editing.tempoType"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || !result.value.at("value").is_string())
					return;
				m_type = result.value.at("value").get<std::string>();
				show();
			});
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				followTransport(result.value);
			});
		requestProject();
	}

	TempoEditor::~TempoEditor()
	{
		m_curve.reset();
		m_signatures.reset();
		if (Rml::Element* document = m_document.get())
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown,
					 Rml::EventId::Mousedown, Rml::EventId::Mousescroll})
				document->RemoveEventListener(id, this, id == Rml::EventId::Mousedown);
	}

	void TempoEditor::send(const std::string& command, Json parameters)
	{
		m_binding.send(command, std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					refused(result.error);
			});
	}

	void TempoEditor::refused(const std::string& error)
	{
		logging::warning("An edit in the tempo track editor failed: {}", error);
		if (Rml::Element* notification = m_document ? m_document->GetElementById("edit-refused") : nullptr)
			notification->SetAttribute("text", error);
		show(); // the fields show the project's values again
	}

	void TempoEditor::requestProject()
	{
		if (m_loading)
		{
			m_stale = true;
			return;
		}
		m_loading = true;
		m_binding.projectReads().read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				if (result.ok())
				{
					const Json& project = result.value;
					m_snap = engine::snapSettingsFrom(project.at("snap"), m_snap);
					m_quantize = engine::midi::quantizeSettingsFromJson(project.at("quantize"));
					m_markers.clear();
					for (const Json& marker : project.at("markers"))
					{
						m_markers.push_back(marker.at("positionSamples").get<time::Samples>());
						if (!marker.at("endSamples").is_null())
							m_markers.push_back(marker.at("endSamples").get<time::Samples>());
					}
					if (m_curve)
						m_curve->setTempo(readTempo(project));
					if (m_signatures)
						m_signatures->setTime(projectTime(project));
				}
				show();
				if (std::exchange(m_stale, false))
					requestProject();
			});
	}

	void TempoEditor::followTransport(const Json& status)
	{
		m_cursor = status.at("position").get<int64_t>();
		// While playing the cursor moves without events: Current Tempo reads the playback position once a frame
		// (#831), as the transport bar's tempo field does.
		if (status.at("playing").get<bool>())
		{
			if (!m_playback)
				m_playback = m_binding.watch<int64_t>(
					m_document.get(), [this] { return m_engine.playbackPosition(); },
					[this](const int64_t& sample)
					{
						m_cursor = sample;
						followCursor();
						placeCursor();
						record(false);
						showCurrentTempo();
						return true;
					});
		}
		else
		{
			m_playback.reset();
			m_recording.reset(); // with the playback that it recorded
			if (std::exchange(m_autoScrollSuspended, false))
				showAutoScroll();
		}
		followCursor();
		show();
	}

	bool TempoEditor::showCurrentTempo()
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr || !m_curve)
			return false;
		auto* control = dynamic_cast<Rml::ElementFormControl*>(document->GetElementById("current-tempo"));
		const std::string value = tempoText(currentTempo(m_curve->tempo().time, m_cursor));
		if (control == nullptr || control->IsPseudoClassSet("focus") || control->GetValue() == value)
			return false; // what is being typed stays
		m_showing = true;
		control->SetValue(value);
		m_showing = false;
		return true;
	}

	void TempoEditor::show()
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr || !m_curve)
			return;
		const ProjectTempo& tempo = m_curve->tempo();
		// The fields' change events that showing sends aren't the user's.
		const auto set = [this, document](const char* id, const std::string& value)
		{
			if (auto* control = dynamic_cast<Rml::ElementFormControl*>(document->GetElementById(id));
				control != nullptr && control->GetValue() != value)
			{
				m_showing = true;
				control->SetValue(value);
				m_showing = false;
			}
		};
		if (Rml::Element* active = document->GetElementById("tempo-track-active"))
			active->SetClass("checked", tempo.active);
		Rml::ElementList tools;
		document->QuerySelectorAll(tools, "[tempo-tool]");
		for (Rml::Element* button : tools)
			button->SetClass("checked", attribute(*button, "tempo-tool") == toolName(m_tool));
		set("tempo-type", m_type);
		// The limits the user set; an empty one follows the events.
		for (const auto& [field, limit] :
			{std::pair{"tempo-lower-limit", &tempo.lowerText}, std::pair{"tempo-upper-limit", &tempo.upperText}})
			if (const Rml::Element* element = document->GetElementById(field);
				element != nullptr && !element->IsPseudoClassSet("focus")) // what is being typed stays
				set(field, *limit);
		if (!tempo.active)
			m_recording.reset(); // nobody hears the tempo track
		showRecording();
		showCurrentTempo(); // the fixed tempo, or the tempo at the cursor
		// The info line: the first selected event.
		const std::vector<int64_t>& selection = m_curve->selection();
		const std::vector<time::TempoPoint>& points = tempo.tempoTrack.points();
		const auto first = std::find_if(points.begin(), points.end(), [&selection](const time::TempoPoint& point)
			{ return std::find(selection.begin(), selection.end(), point.position) != selection.end(); });
		if (Rml::Element* info = document->GetElementById("tempo-info"))
			info->SetClass("hidden", first == points.end());
		if (first != points.end())
		{
			if (Rml::Element* position = document->GetElementById("tempo-position"))
			{
				const std::string text = Rml::StringUtilities::EncodeRml(
					formatTime(TimeFormat::BarsBeats, tempo.tempo.toSeconds(first->position), tempo.time));
				if (position->GetInnerRML() != text)
					position->SetInnerRML(text);
			}
			set("tempo-value", tempoText(first->bpm));
			set("tempo-ramp", first->ramp ? "ramp" : "jump");
		}
		// Or the first selected time signature event: its bar as the ruler counts them, and its signature.
		std::optional<time::SignatureChange> signature;
		if (m_signatures)
			for (const time::SignatureChange& change : tempo.time.signatures.changes())
				if (!signature &&
					std::find(m_signatures->selection().begin(), m_signatures->selection().end(), change.bar) !=
						m_signatures->selection().end())
					signature = change;
		if (Rml::Element* info = document->GetElementById("signature-info"))
			info->SetClass("hidden", !signature);
		if (signature)
		{
			if (Rml::Element* position = document->GetElementById("signature-position"))
			{
				const std::string text = std::to_string(signature->bar + 1 + tempo.time.barOffset);
				if (position->GetInnerRML() != text)
					position->SetInnerRML(text);
			}
			set("signature-value",
				std::to_string(signature->signature.numerator) + "/" +
					std::to_string(signature->signature.denominator));
		}
		place();
	}

	double TempoEditor::areaWidth() const
	{
		Rml::Element* area = m_document ? m_document->GetElementById("tempo-curve-area") : nullptr;
		const Rml::Context* context = area != nullptr ? area->GetContext() : nullptr;
		return context == nullptr ? 0.0 : area->GetClientWidth() / context->GetDensityIndependentPixelRatio();
	}

	void TempoEditor::place()
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr || !m_curve)
			return;
		// The whole project or the stretch zoomed to, with a little room either side.
		const ProjectTempo& tempo = m_curve->tempo();
		m_zoom.setRange(0.0, tempo.length, g_minZoom);
		const double width = std::max(1.0, areaWidth() - (2.0 * g_editorEdge));
		const double scale = m_zoom.length() / width;
		const double start = m_zoom.from() - (g_editorEdge * scale);
		m_viewStart = start;
		m_viewScale = scale;
		m_curve->setView(start, scale);
		if (m_signatures)
			m_signatures->setView(start, scale);
		if (auto* ruler = dynamic_cast<Ruler*>(document->GetElementById("tempo-ruler")))
		{
			ruler->setScale(rulerScale(TimeFormat::BarsBeats, tempo.time));
			ruler->SetAttribute("start", start);
			ruler->SetAttribute("scale", scale);
		}
		if (Rml::Element* scaleLabels = document->GetElementById("tempo-scale"))
		{
			const auto [lower, upper] = visibleTempo(tempo);
			std::string rml;
			constexpr int labels = 4;
			for (int i = 0; i <= labels; ++i)
				rml += R"(<div class="tempo-scale-label">)" +
					std::to_string(std::lround(upper - ((upper - lower) * static_cast<double>(i) / labels))) + "</div>";
			if (attribute(*scaleLabels, "labels") != rml)
			{
				scaleLabels->SetAttribute("labels", rml);
				scaleLabels->SetInnerRML(rml);
				for (int i = 0; i < scaleLabels->GetNumChildren(); ++i)
				{
					const Rml::Property top(
						100.0F * static_cast<float>(i) / static_cast<float>(labels), Rml::Unit::PERCENT);
					scaleLabels->GetChild(i)->SetProperty(Rml::PropertyId::Top, top);
				}
			}
		}
		placeCursor();
	}

	void TempoEditor::placeCursor()
	{
		Rml::Element* cursor = m_document ? m_document->GetElementById("tempo-cursor") : nullptr;
		if (cursor == nullptr || !m_curve)
			return;
		const double seconds = static_cast<double>(m_cursor) / m_curve->tempo().time.sampleRate;
		cursor->SetProperty(Rml::PropertyId::Left, dp((seconds - m_viewStart) / m_viewScale));
	}

	void TempoEditor::zoomAt(float x, double factor)
	{
		Rml::Element* area = m_document ? m_document->GetElementById("tempo-curve-area") : nullptr;
		if (area == nullptr)
			return;
		const Rml::Context* context = area->GetContext();
		const float ratio = context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
		const double at = m_viewStart + ((x - area->GetAbsoluteOffset(Rml::BoxArea::Content).x) / ratio * m_viewScale);
		if (m_zoom.zoomAround(factor, at, (at - m_zoom.from()) / m_zoom.length()))
			place();
	}

	void TempoEditor::zoom(const std::string& action)
	{
		if (!canZoom(action))
			return;
		const double cursor = m_curve ? static_cast<double>(m_cursor) / m_curve->tempo().time.sampleRate : 0.0;
		const double at =
			cursor >= m_zoom.from() && cursor <= m_zoom.to() ? cursor : (m_zoom.from() + m_zoom.to()) / 2.0;
		if (action == "full")
			m_zoom.showRange(0.0, 0.0, m_curve ? m_curve->tempo().length : 0.0);
		else
			m_zoom.zoomAround(action == "in" ? 0.5 : 2.0, at, (at - m_zoom.from()) / m_zoom.length());
		place();
	}

	void TempoEditor::wheel(Rml::Event& event)
	{
		// Over the curve, the time signature display or the ruler.
		const Rml::Element* element = event.GetTargetElement();
		while (element != nullptr && element->GetId() != "tempo-curve-area" && element->GetId() != "signature-area" &&
			element->GetId() != "tempo-ruler")
			element = element->GetParentNode();
		if (element == nullptr)
			return;
		const float turned = wheelTurn(event);
		if (event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0)
			zoomAt(event.GetParameter<float>("mouse_x", 0.0F), std::pow(TimelineZoom<double>::g_wheelZoom, turned));
		else if (m_zoom.showRange(m_zoom.from() + (turned * TimelineZoom<double>::g_wheelScroll * m_zoom.length()), 0.0,
					 m_zoom.length()))
			place();
		event.StopPropagation();
	}

	// Auto-scroll (reference manual pp. 316-317, 1448), as in the key and the audio part editor.

	void TempoEditor::followCursor()
	{
		if (!m_playback || !m_curve || !m_autoScroll.on() || m_autoScrollSuspended)
			return;
		const double cursor = static_cast<double>(m_cursor) / m_curve->tempo().time.sampleRate;
		bool changed = false;
		if (m_autoScroll.mode() == AutoScrollMode::Stationary)
			changed = m_zoom.showRange(cursor, 0.5, m_zoom.length());
		else if (cursor < m_zoom.from() || cursor >= m_zoom.to())
			changed = m_zoom.showRange(cursor, 0.0, m_zoom.length());
		if (changed)
			place();
	}

	void TempoEditor::suspendAutoScroll()
	{
		if (!m_autoScroll.on() || !m_autoScroll.suspendWhenEditing() || !m_playback)
			return;
		m_autoScrollSuspended = true;
		showAutoScroll();
	}

	void TempoEditor::toggleAutoScroll()
	{
		m_autoScroll.setOn(std::exchange(m_autoScrollSuspended, false) || !m_autoScroll.on());
		showAutoScroll();
		followCursor();
	}

	void TempoEditor::showAutoScroll()
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr)
			return;
		if (Rml::Element* button = document->GetElementById("tempo-auto-scroll"))
		{
			button->SetClass("checked", m_autoScroll.on());
			button->SetClass("suspended", m_autoScrollSuspended);
		}
		const std::string mode = m_autoScroll.mode() == AutoScrollMode::Stationary ? "stationary" : "page";
		Rml::ElementList items;
		document->QuerySelectorAll(items, "[tempo-auto-scroll]");
		for (Rml::Element* item : items)
		{
			const std::string name = attribute(*item, "tempo-auto-scroll");
			setChecked(*item, name == "suspend" ? m_autoScroll.suspendWhenEditing() : name == mode);
		}
	}

	// Tempo recording (reference manual p. 1453).

	double TempoEditor::recordTarget() const
	{
		const Rml::Element* slider = m_document ? m_document->GetElementById("tempo-record-slider") : nullptr;
		if (!m_recording || slider == nullptr)
			return 0.0;
		const double percent = slider->GetAttribute<float>("value", 0.0F);
		return rounded(m_recording->base * (1.0 + (percent / 100.0)));
	}

	void TempoEditor::record(bool now)
	{
		// Between two events the project's tempo is read again, so that the cursor's position in ticks is right.
		if (!m_recording || !m_playback || (!now && (m_recording->waiting || m_loading)))
			return;
		const double bpm = recordTarget();
		const TimeContext& time = m_curve->tempo().time;
		const double step = g_recordStep * time.sampleRate;
		if (bpm == m_recording->last ||
			(!now && m_recording->at && std::abs(static_cast<double>(m_cursor - *m_recording->at)) < step))
			return;
		m_recording->last = bpm;
		m_recording->at = m_cursor;
		m_recording->waiting = true;
		const time::Ticks position = time.tempo.toTicks(static_cast<double>(m_cursor) / time.sampleRate);
		// A jump, so that the tempo of what has played stays. It would end a ramp that the cursor is in, whose type is
		// the event's after it, so the ramp goes to its tempo a tick before the jump.
		Json commands = Json::array();
		const auto addEvent = [&commands](time::Ticks at, double tempo, bool ramp)
		{
			commands.push_back(
				{{"command", "tempo.add"}, {"parameters", {{"position", at}, {"bpm", tempo}, {"ramp", ramp}}}});
		};
		const std::vector<time::TempoPoint>& points = time.tempo.points();
		const auto next = std::find_if(points.begin(), points.end(),
			[position](const time::TempoPoint& point) { return point.position >= position; });
		if (next != points.begin() && next != points.end() && next->ramp && std::prev(next)->position < position - 1)
			addEvent(position - 1, time.tempo.bpmAt(position - 1), true);
		addEvent(position, bpm, false);
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.recordTempo")}, {"merge", m_recording->key},
				{"commands", std::move(commands)}},
			[this, alive = std::weak_ptr<bool>(m_alive), key = m_recording->key](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (m_recording && m_recording->key == key)
					m_recording->waiting = false;
				if (!result.ok())
				{
					m_recording.reset();
					refused(result.error);
				}
			});
	}

	void TempoEditor::startRecording()
	{
		if (!m_curve || !m_curve->tempo().active)
			return;
		Recording recording;
		recording.key = "tempoRecording-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		recording.base = currentTempo(m_curve->tempo().time, m_cursor);
		recording.last = rounded(recording.base);
		m_recording = std::move(recording);
		showRecording();
	}

	void TempoEditor::stopRecording()
	{
		if (!m_recording)
			return;
		record(true); // where the slider stands, if that isn't recorded yet
		m_recording.reset();
		showRecording();
	}

	void TempoEditor::showRecording()
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr || !m_curve)
			return;
		if (Rml::Element* button = document->GetElementById("tempo-record"))
		{
			button->SetClass("checked", m_recording.has_value());
			setEnabled(*button, m_curve->tempo().active);
		}
		if (Rml::Element* slider = document->GetElementById("tempo-record-slider"))
		{
			setEnabled(*slider, m_recording.has_value());
			if (!m_recording && slider->GetAttribute<float>("value", 0.0F) != 0.0F)
			{
				m_showing = true;
				slider->SetAttribute("value", 0);
				m_showing = false;
			}
		}
		if (Rml::Element* value = document->GetElementById("tempo-record-value"))
		{
			const std::string text = m_recording ? tempoText(recordTarget()) : std::string();
			if (value->GetInnerRML() != text)
				value->SetInnerRML(text);
		}
	}

	engine::SnapGrid TempoEditor::snapGrid() const
	{
		const ProjectTempo& tempo = m_curve->tempo();
		engine::SnapGrid grid;
		grid.tempo = tempo.tempo;
		grid.signatures = tempo.time.signatures;
		grid.sampleRate = tempo.time.sampleRate;
		grid.quantize = m_quantize;
		grid.frameRate = m_snap.format == engine::GridFormat::UserFrames
			? time::FrameRate{tempo.time.userFramesPerSecond, false, false}
			: tempo.time.frameRate;
		grid.startTime = tempo.time.startTime;
		const double scale = m_viewScale > 0.0 ? m_viewScale : 0.01;
		const double quarter = 60.0 / tempo.tempo.bpmAt(tempo.tempo.toTicks(m_viewStart)); // seconds
		for (time::Ticks step = 2 * time::g_ticksPerQuarter; step >= time::g_ticksPerQuarter / 16; step /= 2)
			if (static_cast<double>(step) / static_cast<double>(time::g_ticksPerQuarter) * quarter / scale >=
				g_minGridWidth)
				grid.zoomStep = step;
		return grid;
	}

	double TempoEditor::snapped(
		double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets) const
	{
		if (m_curve == nullptr)
			return seconds;
		const ProjectTempo& tempo = m_curve->tempo();
		const double rate = tempo.time.sampleRate;
		engine::SnapTarget target;
		target.position = std::llround(seconds * rate);
		if (from)
			target.from = std::llround(*from * rate);
		target.cursor = m_cursor;
		target.range = std::llround(g_magnet * m_viewScale * rate);
		target.magnets = magnets;
		target.magnets.insert(target.magnets.end(), m_markers.begin(), m_markers.end());
		const time::Position at = engine::snap(m_snap, snapGrid(), target);
		return static_cast<double>(time::toSamples(at, tempo.tempo, rate)) / rate;
	}

	void TempoEditor::click(const Rml::Element& target)
	{
		for (const Rml::Element* element = &target; element != nullptr; element = element->GetParentNode())
		{
			const std::string& id = element->GetId();
			if (element->HasAttribute("tempo-tool"))
			{
				const std::string name = attribute(*element, "tempo-tool");
				m_tool = TempoTool::Select;
				for (const TempoTool tool : {TempoTool::Draw, TempoTool::Erase, TempoTool::Zoom})
					if (name == toolName(tool))
						m_tool = tool;
				show();
				return;
			}
			if (element->HasAttribute("disabled"))
				return;
			if (element->HasAttribute("dialog"))
			{
				if (m_openDialog)
					m_openDialog(attribute(*element, "dialog"));
				return;
			}
			if (element->HasAttribute("tempo-auto-scroll"))
			{
				const std::string choice = attribute(*element, "tempo-auto-scroll");
				if (choice == "suspend")
					m_autoScroll.setSuspendWhenEditing(!m_autoScroll.suspendWhenEditing());
				else
					m_autoScroll.setMode(choice == "stationary" ? AutoScrollMode::Stationary : AutoScrollMode::Page);
				showAutoScroll();
				followCursor();
				return;
			}
			if (id == "tempo-auto-scroll")
			{
				toggleAutoScroll();
				return;
			}
			if (id == "tempo-track-active")
			{
				m_binding.send("project.set", {{"tempoTrackActive", !m_curve->tempo().active}});
				return;
			}
			if (id == "tempo-record")
			{
				if (m_recording)
					stopRecording();
				else
					startRecording();
				return;
			}
			if (id == "tempo-recording-open")
			{
				Rml::Element* panel = m_document->GetElementById("tempo-recording");
				if (panel == nullptr)
					return;
				const bool open = panel->IsClassSet("hidden");
				panel->SetClass("hidden", !open);
				m_document->GetElementById("tempo-recording-open")->SetClass("checked", open);
				if (!open)
					stopRecording(); // nobody sees that it records
				return;
			}
		}
	}

	void TempoEditor::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_curve)
			return;
		if (event == Rml::EventId::Mousescroll)
		{
			wheel(event);
			return;
		}
		if (event == Rml::EventId::Mousedown)
		{
			// An edit suspends auto-scroll (p. 317), before the curve or the time signature display takes the press.
			for (const Rml::Element* element = target; element != nullptr; element = element->GetParentNode())
				if ((element->GetId() == "tempo-curve-area" && m_tool != TempoTool::Zoom) ||
					element->GetId() == "signature-area")
					suspendAutoScroll();
			return;
		}
		if (event == Rml::EventId::Keydown)
		{
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			if ((key == Rml::Input::KI_BACK || key == Rml::Input::KI_DELETE) && target->GetTagName() != "input")
			{
				m_curve->removeSelected();
				if (m_signatures)
					m_signatures->removeSelected();
			}
			return;
		}
		const ProjectTempo& tempo = m_curve->tempo();
		const std::string id = target->GetId();
		if (event == Rml::EventId::Click)
		{
			click(*target);
			return;
		}
		// Change: the type of new events, the current tempo and the info line's fields.
		if (m_showing)
			return;
		if (id == "tempo-record-slider")
		{
			record(false);
			showRecording();
			return;
		}
		const auto value = event.GetParameter<Rml::String>("value", "");
		if (id == "tempo-type" && value != m_type && !value.empty())
		{
			m_type = value;
			m_binding.send("settings.set", {{"key", "editing.tempoType"}, {"value", value}});
			return;
		}
		char* end = nullptr;
		const double bpm = std::strtod(value.c_str(), &end);
		const bool number = end != value.c_str() && bpm >= time::g_minBpm && bpm <= time::g_maxBpm;
		const bool entered = event.GetParameter<bool>("linebreak", false); // text fields change on Enter
		if (id == "current-tempo" && entered)
		{
			if (number && rounded(bpm) != rounded(currentTempo(tempo.time, m_cursor)))
			{
				const auto [command, parameters] = currentTempoCommand(tempo.time, tempo.active, m_cursor, bpm);
				send(command, parameters);
			}
			// Enter ends the typing: the field shows Current Tempo again, which the change updates, and what isn't a
			// tempo goes, so that it keeps following the cursor (#831), as the track list's field does.
			if (auto* field = dynamic_cast<Rml::ElementFormControl*>(event.GetTargetElement()))
				field->Blur();
			showCurrentTempo();
			return;
		}
		if ((id == "tempo-lower-limit" || id == "tempo-upper-limit") && entered)
		{
			event.GetTargetElement()->Blur(); // the field shows the project's limit again
			if (const auto limits = tempoLimitParameters(id == "tempo-lower-limit" ? "lower" : "upper", value))
				send("tempo.setLimits", *limits);
			else
				show(); // what isn't a tempo goes
			return;
		}
		if (id == "signature-value" && entered && m_signatures)
		{
			if (const auto signature = parseSignature(value))
			{
				Json events = Json::array();
				for (const int64_t bar : m_signatures->selection())
					events.push_back(
						{{"bar", bar}, {"numerator", signature->first}, {"denominator", signature->second}});
				if (!events.empty())
					send("signature.set", {{"events", events}});
			}
			return;
		}
		const std::vector<int64_t>& selection = m_curve->selection();
		if (selection.empty())
			return;
		if (id == "tempo-value" && number && entered)
		{
			Json events = Json::array();
			for (const int64_t position : selection)
				events.push_back({{"position", position}, {"bpm", rounded(bpm)}});
			send("tempo.set", {{"events", events}});
		}
		else if (id == "tempo-ramp" && (value == "ramp" || value == "jump"))
		{
			Json events = Json::array();
			for (const int64_t position : selection)
				if (position != 0) // nothing ramps to the first
					events.push_back({{"position", position}, {"ramp", value == "ramp"}});
			if (!events.empty())
				send("tempo.set", {{"events", events}});
		}
	}
}
