// SPDX-License-Identifier: GPL-3.0-or-later
// Event volume and volume curves in the event display (#139, reference manual pp. 398-402): the volume lines of audio
// events, the event volume control, the draw tool's curve points, the erase tool on them and Remove Volume Curve.
// docs/features/volume-curves.md describes them.
#include "engine/audio/fades.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "ui/eventdisplay.h"
#include "ui/eventwaveforms.h"

#include <RmlUi/Core/Element.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		constexpr double g_handleSize =
			8.0; // dp at the bottom of a lane, and around the event volume control, that grab it
		constexpr double g_faderInset = 16.0; // dp from an event's start to its volume control's middle, past its edge
		constexpr double g_pointReach = 6.0;  // dp around a curve point or the volume line that grab them
		constexpr double g_resizeEdge = 6.0;  // dp at an event's edge that resize it, as g_edge in eventediting.cpp
		constexpr double g_fineVolume = 0.1;  // of the mouse's movement that moves the control with Shift
		constexpr double g_wheelVolume = 1.0; // dB a line of the mouse wheel
		constexpr double g_wheelFade = 10.0;  // dp of the display a line of the mouse wheel moves a fade's end
		constexpr double g_editorEdge = 6.0;  // dp either side of the volume curve editor's borders that grab a control
		constexpr double g_editorCorner =
			12.0; // dp at its corners and the middle of its borders, the tilt and scale ones
		constexpr double g_editorMargin = 10.0; // dp between the editor's box and the points in it

		double gain(double db)
		{
			return std::pow(10.0, db / 20.0);
		}
	}

	double EventDisplay::volumeFraction(const Shown& shown, double y) const
	{
		const double top = m_laneTops[shown.lane];
		const double bottom = m_laneTops[shown.lane + 1];
		return bottom > top ? std::clamp((bottom - (y + m_view.top)) / (bottom - top), 0.0, 1.0) : 0.0;
	}

	double EventDisplay::draggedVolume(uint64_t event) const
	{
		const AudioFades& fades = m_fades.at(event);
		const auto pressed = m_fades.find(m_dragEvent);
		const auto shown = std::find_if(
			m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_dragEvent; });
		// The pressed event can go during the drag, with an undo or a remote client: then no volume changes.
		if (m_drag != Drag::Volume || !m_dragMoved || pressed == m_fades.end() || shown == m_events.end() ||
			!std::binary_search(m_selection.begin(), m_selection.end(), event))
			return fades.volume;
		// Every selected event gets the volume that the pressed one gets, as with fades.
		const double height = m_laneTops[shown->lane + 1] - m_laneTops[shown->lane];
		const double fraction = std::clamp(
			(gain(pressed->second.volume) / g_volumeLineTop) - (height > 0.0 ? m_dragDy / height : 0.0), 0.0, 1.0);
		return engine::volumeDb(fraction * g_volumeLineTop);
	}

	std::optional<double> EventDisplay::faderOf(const Shown& shown) const
	{
		// At the bottom left (reference manual p. 401), on events wide enough for it beside their edges.
		const double inset = g_faderInset * m_view.scale;
		return shown.end - shown.start >= 2.0 * inset ? std::optional<double>(shown.start + inset) : std::nullopt;
	}

	bool EventDisplay::volumeDown(const Shown& shown, double x, double y)
	{
		// Only selected events show their volume control (showVolume), so only theirs can be grabbed, as the fade
		// handles.
		const auto fades = m_fades.find(shown.id);
		const std::optional<double> fader = faderOf(shown);
		if (fades == m_fades.end() || !(fades->second.rate > 0.0) || !fader ||
			!std::binary_search(m_selection.begin(), m_selection.end(), shown.id) ||
			m_laneTops[shown.lane + 1] - (y + m_view.top) > g_handleSize ||
			std::abs(x - ((*fader - m_view.start) / m_view.scale)) > g_handleSize)
			return false;
		m_dragEvent = shown.id;
		m_drag = Drag::Volume;
		m_volumeDy = 0.0;
		return true;
	}

	void EventDisplay::volumeMove(double dy, bool fine)
	{
		// From where the control is, so that pressing or letting go of Shift doesn't make it jump.
		m_dragDy += (dy - m_volumeDy) * (fine ? g_fineVolume : 1.0);
		m_volumeDy = dy;
		showFades();
	}

	void EventDisplay::showVolumeReadout()
	{
		if (m_drag == Drag::RangeVolume)
		{
			showRangeVolumeReadout();
			return;
		}
		const auto shown = std::find_if(
			m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_dragEvent; });
		const std::optional<double> fader = shown != m_events.end() ? faderOf(*shown) : std::nullopt;
		const bool dragging = m_drag == Drag::Volume && m_dragMoved && fader && m_fades.count(m_dragEvent) != 0;
		m_volumeReadout->SetClass("shown", dragging);
		if (!dragging)
			return;
		const double volume = draggedVolume(m_dragEvent);
		std::array<char, 48> text{};
		std::snprintf(text.data(), text.size(), "%.1f dB (%+.1f)", volume, volume - m_fades.at(m_dragEvent).volume);
		m_volumeReadout->SetInnerRML(text.data());
		m_volumeReadout->SetProperty(Rml::PropertyId::Left,
			Rml::Property(static_cast<float>(((*fader - m_view.start) / m_view.scale) + g_handleSize), Rml::Unit::DP));
		m_volumeReadout->SetProperty(Rml::PropertyId::Top,
			Rml::Property(static_cast<float>(m_laneTops[shown->lane] - m_view.top), Rml::Unit::DP));
	}

	bool EventDisplay::wheelVolume(double x, double y, double lines, bool fades)
	{
		const Shown* shown = eventAt(x, y);
		if (shown == nullptr || lines == 0.0)
			return false;
		const auto found = m_fades.find(shown->id);
		if (found == m_fades.end() || !(found->second.rate > 0.0))
			return false;
		const AudioFades& audio = found->second;
		// Lines faster than the project reads after them, several in a frame on a quick turn, go on from what the
		// wheel sent last, which the record keeps until the project has it.
		const std::string key = std::to_string(shown->id);
		const Json* record = m_binding.shown(m_wheelSteps, m_read);
		const Json sent = record != nullptr && record->contains(key) ? record->at(key) : Json::object();
		const auto send = [this, &key](const char* description, const char* command, Json parameters, Json value)
		{
			m_binding.sendStep(0, m_wheelSteps, description,
				Json::array({{{"command", command}, {"parameters", std::move(parameters)}}}),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && !result.ok())
						showRefusal(result.error);
				},
				{{key, std::move(value)}});
		};
		if (!fades)
		{
			// Up, which turns the wheel by negative lines, is louder.
			const double from = sent.value("volume", audio.volume);
			const double volume =
				std::clamp(from - (lines * g_wheelVolume), engine::g_minEventVolume, engine::g_maxEventVolume);
			if (volume != from)
				send("Change event volume", "audioEvent.set", {{"event", shown->id}, {"volume", volume}},
					{{"volume", volume}});
			return true;
		}
		// The fade in's end in the event's left half, the fade out's start in its right half (p. 382): up lengthens.
		const bool in = m_view.start + (x * m_view.scale) < (shown->start + shown->end) / 2.0;
		const int64_t own = sent.value(in ? "fadeIn" : "fadeOut", (in ? audio.in : audio.out).length);
		const int64_t other = sent.value(in ? "fadeOut" : "fadeIn", (in ? audio.out : audio.in).length);
		const int64_t length = std::clamp<int64_t>(own - std::llround(lines * g_wheelFade * m_view.scale * audio.rate),
			0, std::max<int64_t>(0, audio.fadeRoom - other));
		if (length != own)
			send("Change fades", "audioEvent.setFades",
				{{"event", shown->id}, {in ? "fadeIn" : "fadeOut", {{"length", length}}}, {"wholeGroups", true}},
				{{in ? "fadeIn" : "fadeOut", length}});
		return true;
	}

	void EventDisplay::volumeUp()
	{
		Json commands = Json::array();
		for (const uint64_t id : m_fades.count(m_dragEvent) != 0 ? selectedAudio() : std::vector<uint64_t>())
			commands.push_back(
				{{"command", "audioEvent.set"}, {"parameters", {{"event", id}, {"volume", draggedVolume(id)}}}});
		m_drag = Drag::None;
		m_dragMoved = false;
		m_dragDy = 0.0;
		m_volumeDy = 0.0;
		if (!commands.empty())
			edit("history.transaction", {{"description", "Change event volume"}, {"commands", std::move(commands)}});
		showFades();
	}

	std::optional<std::pair<double, double>> EventDisplay::rangeVolumeHandle() const
	{
		const std::optional<EditorBox> box = rangeBox();
		if (!box || !rangeHasAudio())
			return std::nullopt;
		// At the top edge's middle.
		return std::make_pair((box->left + box->right) / 2.0, box->top);
	}

	bool EventDisplay::rangeVolumeDown(double x, double y)
	{
		const std::optional<std::pair<double, double>> handle = rangeVolumeHandle();
		if (!handle || std::abs(x - handle->first) > g_handleSize || std::abs(y - handle->second) > g_handleSize)
			return false;
		// The volume the audio in the range plays at now: the curve of the first event crossing it, at the range's
		// start, or 0 dB where it has none.
		m_rangeVolumeBase = 0.0;
		if (m_range)
			for (const Shown& shown : m_events)
			{
				if (!shown.audio || shown.lane >= m_laneTracks.size() ||
					std::find(m_range->tracks.begin(), m_range->tracks.end(), m_laneTracks[shown.lane]) ==
						m_range->tracks.end() ||
					samples(shown.start) >= m_range->end || samples(shown.end) <= m_range->start)
					continue;
				const auto fades = m_fades.find(shown.id);
				if (fades != m_fades.end() && fades->second.timeRate > 0.0 && !fades->second.curve.empty())
				{
					const double at = static_cast<double>(m_range->start) / m_time.sampleRate;
					const double position =
						static_cast<double>(fades->second.offset) + ((at - shown.start) * fades->second.timeRate);
					m_rangeVolumeBase =
						engine::volumeDb(engine::curveGain(engine::gainPoints(fades->second.curve), position));
				}
				break;
			}
		m_drag = Drag::RangeVolume;
		m_dragDy = 0.0;
		m_volumeDy = 0.0;
		return true;
	}

	double EventDisplay::rangeDraggedVolume() const
	{
		const std::optional<EditorBox> box = rangeBox();
		if (m_drag != Drag::RangeVolume || !box)
			return m_rangeVolumeBase;
		// As the event volume control: the drag's dy dp over the range's height, from where the handle was pressed.
		const double height = box->bottom - box->top;
		const double fraction = std::clamp(
			(gain(m_rangeVolumeBase) / g_volumeLineTop) - (height > 0.0 ? m_dragDy / height : 0.0), 0.0, 1.0);
		return std::clamp(
			engine::volumeDb(fraction * g_volumeLineTop), engine::g_minEventVolume, engine::g_maxEventVolume);
	}

	void EventDisplay::rangeVolumeMove(double dy, bool fine)
	{
		// From where the handle is, so that pressing or letting go of Shift doesn't make it jump (p. 402).
		m_dragDy += (dy - m_volumeDy) * (fine ? g_fineVolume : 1.0);
		m_volumeDy = dy;
		showVolumeReadout();
	}

	void EventDisplay::showRangeVolumeReadout()
	{
		const std::optional<std::pair<double, double>> handle = rangeVolumeHandle();
		const bool dragging = m_drag == Drag::RangeVolume && m_dragMoved && handle.has_value();
		m_volumeReadout->SetClass("shown", dragging);
		if (!dragging)
			return;
		const double volume = rangeDraggedVolume();
		std::array<char, 48> text{};
		std::snprintf(text.data(), text.size(), "%.1f dB (%+.1f)", volume, volume - m_rangeVolumeBase);
		m_volumeReadout->SetInnerRML(text.data());
		const auto left = static_cast<float>(handle->first + g_handleSize);
		const auto top = static_cast<float>(handle->second - g_handleSize);
		m_volumeReadout->SetProperty(Rml::PropertyId::Left, Rml::Property(left, Rml::Unit::DP));
		m_volumeReadout->SetProperty(Rml::PropertyId::Top, Rml::Property(top, Rml::Unit::DP));
	}

	void EventDisplay::rangeVolumeUp()
	{
		const bool moved = m_dragMoved;
		const double volume = rangeDraggedVolume();
		const std::optional<RangeSelection> range = m_range;
		m_drag = Drag::None;
		m_dragDy = 0.0;
		m_volumeDy = 0.0;
		// One undo step, as the event volume control's release: range.volumeCurve on the range (p. 402).
		if (moved && range && volume != m_rangeVolumeBase)
			edit("range.volumeCurve",
				{{"start", range->start}, {"end", range->end}, {"tracks", range->tracks}, {"volume", volume}});
		showVolumeReadout();
	}

	std::optional<size_t> EventDisplay::curvePointAt(const Shown& shown, double x, double y) const
	{
		const auto fades = m_fades.find(shown.id);
		if (fades == m_fades.end() || !(fades->second.rate > 0.0))
			return std::nullopt;
		std::optional<size_t> found;
		double nearest = g_pointReach;
		for (size_t i = 0; i < fades->second.curve.size(); ++i)
		{
			const auto at = curvePointDp(shown, fades->second.curve[i]);
			if (!at)
				continue;
			const double distance = std::max(std::abs(x - at->first), std::abs(y - at->second));
			if (distance <= nearest)
			{
				nearest = distance;
				found = i;
			}
		}
		return found;
	}

	std::optional<std::pair<double, double>> EventDisplay::curvePointDp(
		const Shown& shown, const engine::VolumePoint& point) const
	{
		const AudioFades& audio = m_fades.at(shown.id);
		const double seconds = shown.start + (static_cast<double>(point.position - audio.offset) / audio.timeRate);
		if (seconds < shown.start || seconds > shown.end)
			return std::nullopt; // the volume line shows no square for it: a split or resize left it outside the event
		const double bottom = m_laneTops[shown.lane + 1] - m_view.top;
		const double height = m_laneTops[shown.lane + 1] - m_laneTops[shown.lane];
		const double fraction = std::clamp(gain(audio.volume) * gain(point.volume) / g_volumeLineTop, 0.0, 1.0);
		return std::make_pair((seconds - m_view.start) / m_view.scale, bottom - (fraction * height));
	}

	bool EventDisplay::curveDown(const Shown& shown, double x, double y)
	{
		const auto fades = m_fades.find(shown.id);
		if (fades == m_fades.end() || !(fades->second.rate > 0.0))
			return false;
		if (!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
			select({shown.id});
		m_dragEvent = shown.id;
		m_dragPoint = curvePointAt(shown, x, y);
		m_dragBend = m_dragPoint ? std::nullopt : bendAt(shown, x, y);
		m_drawnCurve.clear();
		if (m_pressed == "ctrl") // draws a curve (reference manual p. 400)
		{
			m_dragPoint.reset();
			m_dragBend.reset();
			m_drawnCurve.emplace_back(x, y);
		}
		m_curveRectangle = !m_dragPoint && !m_dragBend && m_drawnCurve.empty();
		m_dragDx = 0.0;
		m_dragDy = 0.0;
		m_drag = Drag::VolumePoint;
		return true;
	}

	void EventDisplay::curveMove(double x, double y)
	{
		m_dragDx = x - m_pressX;
		m_dragDy = y - m_pressY;
		drawCurveTo(x, y, false);
		if (m_curveRectangle && m_dragMoved)
			showRectangle(
				true, std::min(m_pressX, x), std::min(m_pressY, y), std::max(m_pressX, x), std::max(m_pressY, y));
		showFades();
	}

	void EventDisplay::drawCurveTo(double x, double y, bool release)
	{
		const auto fades = m_fades.find(m_dragEvent);
		const auto shown = std::find_if(
			m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_dragEvent; });
		if (m_drawnCurve.empty() || fades == m_fades.end() || shown == m_events.end() ||
			!(fades->second.timeRate > 0.0))
			return;
		// Inside the event: past its edges the drawing stays at the edge, where it has one point.
		const double left = (shown->start - m_view.start) / m_view.scale;
		const double right = left + (static_cast<double>(fades->second.length) / fades->second.timeRate / m_view.scale);
		x = std::clamp(x, left, std::max(left, right));
		// ponytail: a point every few dp the mouse goes sideways, and one where it is let go; thin them out if curves
		// get too dense.
		constexpr double step = 4.0;
		const double from = m_drawnCurve.back().first;
		if (x == from || (!release && std::abs(x - from) < step))
			return;
		// Where the drawing goes back over itself, it replaces what it drew there before.
		const auto passed = [from, x](const std::pair<double, double>& point)
		{ return x > from ? point.first > from && point.first <= x : point.first >= x && point.first < from; };
		const auto last = std::prev(m_drawnCurve.end());
		m_drawnCurve.erase(std::remove_if(m_drawnCurve.begin(), last, passed), last);
		m_drawnCurve.emplace_back(x, y);
	}

	std::vector<engine::VolumePoint> EventDisplay::draggedCurve(uint64_t event) const
	{
		const AudioFades& fades = m_fades.at(event);
		std::vector<engine::VolumePoint> curve = fades.curve;
		// A smart control of the volume curve editor dragged (reference manual pp. 400-401).
		if (m_drag == Drag::CurveEditor && event == m_dragEvent)
		{
			curve = editedCurve(event);
			std::stable_sort(curve.begin(), curve.end(),
				[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
			return curve;
		}
		const auto shown =
			std::find_if(m_events.begin(), m_events.end(), [event](const Shown& each) { return each.id == event; });
		if (m_drag != Drag::VolumePoint || event != m_dragEvent || shown == m_events.end() ||
			(m_dragPoint && *m_dragPoint >= curve.size()))
			return curve;
		if (m_dragBend)
		{
			// Up bends the line between the points upwards, down downwards: half the lane's height for half the bend.
			if (*m_dragBend + 1 < curve.size())
			{
				engine::VolumePoint& point = curve[*m_dragBend];
				const double height = m_laneTops[shown->lane + 1] - m_laneTops[shown->lane];
				const double falls = curve[*m_dragBend + 1].volume < point.volume ? -1.0 : 1.0;
				point.curve =
					std::clamp(point.curve - (height > 0.0 ? falls * 2.0 * m_dragDy / height : 0.0), -1.0, 1.0);
			}
			return curve;
		}
		if (m_curveRectangle && (m_dragMoved || m_pressTool == Tool::ObjectSelection))
			return curve; // a rectangle selects points; the object selection tool's click adds no point, unlike the
						  // draw tool's
		const auto pointAt = [this, &fades, &shown](double x, double fraction)
		{
			const double seconds = m_view.start + (x * m_view.scale);
			return engine::VolumePoint{fades.offset +
					std::clamp<int64_t>(std::llround((seconds - shown->start) * fades.timeRate), 0, fades.length),
				engine::volumeDb(fraction * g_volumeLineTop / gain(fades.volume)), 0.0};
		};
		const auto byPosition = [](const engine::VolumePoint& a, const engine::VolumePoint& b)
		{ return a.position < b.position; };
		if (!m_drawnCurve.empty())
		{
			// The drawn points replace those between the first and the last of them.
			std::vector<engine::VolumePoint> drawn;
			drawn.reserve(m_drawnCurve.size());
			for (const auto& [x, y] : m_drawnCurve)
				drawn.push_back(pointAt(x, volumeFraction(*shown, y)));
			std::stable_sort(drawn.begin(), drawn.end(), byPosition);
			curve.erase(
				std::remove_if(curve.begin(), curve.end(), [&drawn](const engine::VolumePoint& point)
					{ return point.position >= drawn.front().position && point.position <= drawn.back().position; }),
				curve.end());
			curve.insert(curve.end(), drawn.begin(), drawn.end());
			std::stable_sort(curve.begin(), curve.end(), byPosition);
			return curve;
		}
		// A new point goes where the press was, until the drag draws a rectangle. The pressed point moves from where it
		// is by the drag's movement (reference manual p. 400: a click only selects it): inside the event.
		double fromX = m_pressX;
		double fraction = volumeFraction(*shown, m_pressY + m_dragDy);
		bool keepsVolume = m_dragDy == 0.0; // a sideways drag keeps the volume exactly
		if (m_dragPoint)
		{
			const engine::VolumePoint& point = curve[*m_dragPoint];
			const double height = m_laneTops[shown->lane + 1] - m_laneTops[shown->lane];
			const double at = shown->start + (static_cast<double>(point.position - fades.offset) / fades.timeRate);
			fromX = (at - m_view.start) / m_view.scale;
			// From the point's own volume, which can be above the line's top where the point is drawn at the top
			// (#683): there a drag down lowers it by the drag's distance, and a drag up leaves it as it is.
			const double from = gain(fades.volume) * gain(point.volume) / g_volumeLineTop;
			fraction = std::clamp(from - (height > 0.0 ? m_dragDy / height : 0.0), 0.0, std::max(from, 1.0));
			keepsVolume = keepsVolume || fraction == from;
		}
		const engine::VolumePoint moved = pointAt(fromX + m_dragDx, fraction);
		if (m_dragPoint)
		{
			curve[*m_dragPoint].position = moved.position;
			if (!keepsVolume)
				curve[*m_dragPoint].volume = moved.volume;
		}
		else
		{
			curve.push_back(moved);
		}
		std::stable_sort(curve.begin(), curve.end(), byPosition);
		return curve;
	}

	std::vector<size_t> EventDisplay::selectedCurvePoints(
		uint64_t event, const std::vector<engine::VolumePoint>& curve) const
	{
		std::vector<size_t> points;
		if (event != m_curveEvent || !std::binary_search(m_selection.begin(), m_selection.end(), event))
			return points;
		for (size_t i = 0; i < curve.size(); ++i)
			if (std::find(m_curvePoints.begin(), m_curvePoints.end(), curve[i]) != m_curvePoints.end())
				points.push_back(i);
		return points;
	}

	void EventDisplay::curveUp(double x, double y)
	{
		drawCurveTo(x, y, true);
		// A click on a point, or a drag that leaves it where it is, changes nothing and makes no undo step.
		if (const auto fades = m_fades.find(m_dragEvent); fades != m_fades.end())
		{
			const std::vector<engine::VolumePoint> curve = draggedCurve(m_dragEvent);
			const bool changed = curve != fades->second.curve;
			const auto shown = std::find_if(
				m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_dragEvent; });
			// A rectangle selects the points in it, with Shift adds them to the selected ones (p. 400).
			if (m_curveRectangle && m_dragMoved && shown != m_events.end())
			{
				if (m_curveEvent != m_dragEvent || m_pressed != "shift")
					m_curvePoints.clear();
				m_curveEvent = m_dragEvent;
				for (const engine::VolumePoint& point : fades->second.curve)
					if (const auto at = curvePointDp(*shown, point); at && at->first >= std::min(m_pressX, x) &&
						at->first <= std::max(m_pressX, x) && at->second >= std::min(m_pressY, y) &&
						at->second <= std::max(m_pressY, y) &&
						std::find(m_curvePoints.begin(), m_curvePoints.end(), point) == m_curvePoints.end())
						m_curvePoints.push_back(point);
			}
			// A click on a point selects it, with Shift adds it to the selected ones or takes it out again (p. 400).
			if (m_dragPoint && *m_dragPoint < fades->second.curve.size() && !changed)
			{
				const engine::VolumePoint& clicked = fades->second.curve[*m_dragPoint];
				if (m_curveEvent != m_dragEvent || m_pressed != "shift")
					m_curvePoints.clear();
				m_curveEvent = m_dragEvent;
				if (const auto found = std::find(m_curvePoints.begin(), m_curvePoints.end(), clicked);
					found != m_curvePoints.end())
					m_curvePoints.erase(found);
				else
					m_curvePoints.push_back(clicked);
			}
			if (changed)
				edit("audioEvent.setVolumeCurve", {{"event", m_dragEvent}, {"points", engine::toJson(curve)}});
		}
		m_dragPoint.reset();
		m_dragBend.reset();
		m_curveRectangle = false;
		m_drawnCurve.clear();
		m_dragDx = 0.0;
		m_dragDy = 0.0;
		m_drag = Drag::None;
		showFades(); // the points selected
	}

	std::optional<size_t> EventDisplay::bendAt(const Shown& shown, double x, std::optional<double> y) const
	{
		const auto fades = m_fades.find(shown.id);
		if (fades == m_fades.end() || !(fades->second.timeRate > 0.0) ||
			!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
			return std::nullopt;
		const AudioFades& audio = fades->second;
		const auto seconds = [&audio, &shown](double position)
		{ return shown.start + ((position - static_cast<double>(audio.offset)) / audio.timeRate); };
		const auto dp = [this](double at) { return (at - m_view.start) / m_view.scale; };
		const std::vector<engine::VolumePoint>& curve = audio.curve;
		for (size_t i = 0; i + 1 < curve.size(); ++i)
		{
			const double left = seconds(static_cast<double>(curve[i].position));
			const double right = seconds(static_cast<double>(curve[i + 1].position));
			// Points outside the event show no square, and no handle beside them (curvePointAt).
			if (left < shown.start || right > shown.end || x <= dp(left) || x >= dp(right))
				continue;
			if (curve[i].volume == curve[i + 1].volume)
				return std::nullopt; // a level line has nothing to bend
			if (!y)
				return i;
			const double middle = static_cast<double>(curve[i].position + curve[i + 1].position) / 2.0;
			const double fraction = std::clamp(
				gain(audio.volume) * engine::curveGain(engine::gainPoints(curve), middle) / g_volumeLineTop, 0.0, 1.0);
			const double bottom = m_laneTops[shown.lane + 1] - m_view.top;
			const double height = m_laneTops[shown.lane + 1] - m_laneTops[shown.lane];
			if (std::abs(x - dp(seconds(middle))) <= g_pointReach &&
				std::abs(*y - (bottom - (fraction * height))) <= g_pointReach)
				return i;
			return std::nullopt;
		}
		return std::nullopt;
	}

	void EventDisplay::showBendHandle()
	{
		std::pair<uint64_t, std::optional<size_t>> bend{0, std::nullopt};
		if (m_mouse && m_tool == Tool::Draw)
			if (const Shown* shown = eventAt(m_mouse->first, m_mouse->second); shown != nullptr)
				bend = {shown->id, bendAt(*shown, m_mouse->first, std::nullopt)};
		if (bend == m_bendShown)
			return;
		m_bendShown = bend;
		showFades();
	}

	bool EventDisplay::nudgeCurvePoints(int direction)
	{
		const auto fades = m_fades.find(m_curveEvent);
		const auto shown = std::find_if(
			m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_curveEvent; });
		if (fades == m_fades.end() || shown == m_events.end())
			return false;
		const AudioFades& audio = fades->second;
		// A nudge before the project read after the last one goes on from the curve that one sent (key repeat).
		std::vector<engine::VolumePoint> curve = sentCurve(m_curveEvent, audio.curve);
		const std::vector<size_t> points = selectedCurvePoints(m_curveEvent, curve);
		if (points.empty())
			return false;
		if (!(audio.timeRate > 0.0))
			return true;
		// A step of the nudge grid at the first selected point, as events nudge by one at the selection's start
		// (reference manual pp. 258, 400), in the event's clip frames.
		const engine::SnapGrid grid = snapGrid(nudgeFormat());
		const int64_t from = samples(
			shown->start + (static_cast<double>(curve[points.front()].position - audio.offset) / audio.timeRate));
		const time::Position step = engine::gridStep(nudgeGridType(), grid, from);
		const int64_t to = step.base == time::TimeBase::Linear
			? from + (direction * step.value)
			: grid.tempo.toSamples(
				  grid.tempo.toTicks(from, grid.sampleRate) + (direction * step.value), grid.sampleRate);
		// The selected points stop together, with the first and last inside the event, as events do (clampMove).
		const int64_t frames =
			std::clamp<int64_t>(std::llround(static_cast<double>(to - from) / grid.sampleRate * audio.timeRate),
				std::min<int64_t>(0, audio.offset - curve[points.front()].position),
				std::max<int64_t>(0, audio.offset + audio.length - curve[points.back()].position));
		if (frames == 0)
			return true;
		m_curvePoints.clear();
		for (const size_t i : points)
		{
			curve[i].position += frames;
			m_curvePoints.push_back(curve[i]); // they stay selected for the next nudge
		}
		std::stable_sort(curve.begin(), curve.end(),
			[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		sendCurve(m_curveEvent, curve);
		return true;
	}

	std::vector<engine::VolumePoint> EventDisplay::sentCurve(
		uint64_t event, const std::vector<engine::VolumePoint>& read) const
	{
		const std::string key = std::to_string(event);
		const Json* record = m_binding.shown(m_curveSteps, m_read);
		return record != nullptr && record->contains(key) ? engine::volumeCurveFromJson(record->at(key)) : read;
	}

	void EventDisplay::sendCurve(uint64_t event, const std::vector<engine::VolumePoint>& curve)
	{
		const Json points = engine::toJson(curve);
		m_binding.sendStep(0, m_curveSteps, "Change volume curve",
			Json::array(
				{{{"command", "audioEvent.setVolumeCurve"}, {"parameters", {{"event", event}, {"points", points}}}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					showRefusal(result.error);
			},
			{{std::to_string(event), points}});
	}

	bool EventDisplay::eraseCurvePoint(const Shown& shown, double x, double y)
	{
		// Only selected events show their points (showVolume), so only theirs can be erased (#670).
		if (!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
			return false;
		const std::optional<size_t> point = curvePointAt(shown, x, y);
		if (!point)
			return false;
		std::vector<engine::VolumePoint> curve = m_fades.at(shown.id).curve;
		curve.erase(curve.begin() + static_cast<std::ptrdiff_t>(*point));
		edit("audioEvent.setVolumeCurve", {{"event", shown.id}, {"points", engine::toJson(curve)}});
		return true;
	}

	// The distance from y dp to the event's volume line at x dp, if the line shows there and x is within the event.
	std::optional<double> EventDisplay::curveLineDistance(const Shown& shown, double x, double y) const
	{
		const auto fades = m_fades.find(shown.id);
		if (fades == m_fades.end() || !(fades->second.rate > 0.0) || !(fades->second.timeRate > 0.0))
			return std::nullopt;
		const std::optional<VolumeLine> line = volumeLine(shown);
		if (!line)
			return std::nullopt;
		const double left = (shown.start - m_view.start) / m_view.scale;
		const double right = (shown.end - m_view.start) / m_view.scale;
		if (x < left || x > right)
			return std::nullopt;
		const double seconds = m_view.start + (x * m_view.scale);
		const double position =
			static_cast<double>(fades->second.offset) + ((seconds - shown.start) * fades->second.timeRate);
		const double fraction =
			std::clamp(line->gain * engine::curveGain(line->points, position) / g_volumeLineTop, 0.0, 1.0);
		const double height = m_laneTops[shown.lane + 1] - m_laneTops[shown.lane];
		const double bottom = m_laneTops[shown.lane + 1] - m_view.top;
		return height > 0.0 ? std::optional<double>(std::abs(y - (bottom - (fraction * height)))) : std::nullopt;
	}

	bool EventDisplay::curveRectangleDown(const Shown& shown, double x, double y)
	{
		// The object selection tool's rectangle onto the volume curve (reference manual p. 400): only selected events
		// show their points, so only theirs a rectangle can select; with no keys or Shift held, which adds the points
		// in it to the selected ones, as the draw tool's rectangle does.
		if (!m_pressed.empty() && m_pressed != "shift")
			return false;
		if (!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
			return false;
		const std::optional<double> onLine = curveLineDistance(shown, x, y);
		if (!onLine || *onLine > g_pointReach)
			return false;
		// At the event's edges a press resizes it, unless it is nearer the volume line than the edge.
		const double left = (shown.start - m_view.start) / m_view.scale;
		const double right = (shown.end - m_view.start) / m_view.scale;
		const double toEdge = std::min(x - left, right - x);
		if (toEdge <= g_resizeEdge && *onLine >= toEdge)
			return false;
		m_dragEvent = shown.id;
		m_dragPoint.reset();
		m_dragBend.reset();
		m_drawnCurve.clear();
		m_curveRectangle = true;
		m_dragDx = 0.0;
		m_dragDy = 0.0;
		m_drag = Drag::VolumePoint;
		return true;
	}

	std::optional<EventDisplay::EditorBox> EventDisplay::curveEditorBox() const
	{
		if (m_curveEvent == 0 || !std::binary_search(m_selection.begin(), m_selection.end(), m_curveEvent))
			return std::nullopt;
		const auto fades = m_fades.find(m_curveEvent);
		if (fades == m_fades.end() || !(fades->second.rate > 0.0) || !(fades->second.timeRate > 0.0))
			return std::nullopt;
		const auto shown = std::find_if(
			m_events.begin(), m_events.end(), [this](const Shown& each) { return each.id == m_curveEvent; });
		if (shown == m_events.end())
			return std::nullopt;
		const std::vector<engine::VolumePoint> curve = sentCurve(m_curveEvent, fades->second.curve);
		const std::vector<size_t> points = selectedCurvePoints(m_curveEvent, curve);
		if (points.size() < 2)
			return std::nullopt;
		double first = 0.0;
		double last = 0.0;
		double low = 1.0;
		double high = 0.0;
		bool any = false;
		for (const size_t i : points)
		{
			const engine::VolumePoint& point = curve[i];
			const double seconds =
				shown->start + (static_cast<double>(point.position - fades->second.offset) / fades->second.timeRate);
			const double fraction =
				std::clamp(gain(fades->second.volume) * gain(point.volume) / g_volumeLineTop, 0.0, 1.0);
			first = any ? std::min(first, seconds) : seconds;
			last = any ? std::max(last, seconds) : seconds;
			low = std::min(low, fraction);
			high = std::max(high, fraction);
			any = true;
		}
		const double laneTop = m_laneTops[shown->lane] - m_view.top;
		const double laneBottom = m_laneTops[shown->lane + 1] - m_view.top;
		const double height = m_laneTops[shown->lane + 1] - m_laneTops[shown->lane];
		const auto yOf = [laneBottom, height](double fraction) { return laneBottom - (fraction * height); };
		return EditorBox{shown->lane, (first - m_view.start) / m_view.scale,
			std::max(laneTop, yOf(high) - g_editorMargin), (last - m_view.start) / m_view.scale,
			std::min(laneBottom, yOf(low) + g_editorMargin)};
	}

	std::optional<EventDisplay::EditorControl> EventDisplay::curveEditorControlAt(double x, double y, bool alt) const
	{
		const std::optional<EditorBox> box = curveEditorBox();
		if (!box || x < box->left - g_editorEdge || x > box->right + g_editorEdge)
			return std::nullopt;
		// The smart controls along the top and the bottom (reference manual pp. 400-401).
		if (std::abs(y - box->top) <= g_editorEdge)
		{
			if (std::abs(x - ((box->left + box->right) / 2.0)) <= g_editorCorner)
				return EditorControl::ScaleVertically;
			if (x - box->left <= g_editorCorner)
				return alt ? EditorControl::CompressLeft : EditorControl::TiltLeft;
			if (box->right - x <= g_editorCorner)
				return alt ? EditorControl::CompressRight : EditorControl::TiltRight;
			return EditorControl::MoveVertically;
		}
		if (std::abs(y - box->bottom) <= g_editorEdge)
			return EditorControl::Stretch;
		if (std::abs(x - box->right) <= g_editorEdge &&
			std::abs(y - ((box->top + box->bottom) / 2.0)) <= g_editorCorner)
			return alt ? EditorControl::ScaleRelativeCenter : EditorControl::ScaleAbsoluteCenter;
		return std::nullopt;
	}

	bool EventDisplay::curveEditorDown(double x, double y)
	{
		// A click on a smart control, Alt and a click on the compressing and the relative center ones (pp. 400-401).
		if (!m_pressed.empty() && m_pressed != "alt")
			return false;
		const std::optional<EditorControl> control = curveEditorControlAt(x, y, m_pressed == "alt");
		if (!control)
			return false;
		m_dragEvent = m_curveEvent;
		m_curveControl = *control;
		m_dragDx = 0.0;
		m_dragDy = 0.0;
		m_drag = Drag::CurveEditor;
		return true;
	}

	void EventDisplay::curveEditorMove(double x, double y)
	{
		m_dragDx = x - m_pressX;
		m_dragDy = y - m_pressY;
		showFades(); // the line and the waveform follow the drag
	}

	void EventDisplay::curveEditorUp(double x, double y)
	{
		(void)x;
		(void)y;
		const auto fades = m_fades.find(m_dragEvent);
		if (fades != m_fades.end())
		{
			const std::vector<engine::VolumePoint> base = sentCurve(m_dragEvent, fades->second.curve);
			const std::vector<size_t> points = selectedCurvePoints(m_dragEvent, base);
			std::vector<engine::VolumePoint> curve = editedCurve(m_dragEvent);
			if (curve != base && !points.empty())
			{
				// The selected points stay selected, at their new values, and the change is one undo step.
				m_curvePoints.clear();
				for (const size_t i : points)
					m_curvePoints.push_back(curve[i]);
				std::stable_sort(curve.begin(), curve.end(),
					[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
				sendCurve(m_dragEvent, curve);
			}
		}
		m_drag = Drag::None;
		m_dragDx = 0.0;
		m_dragDy = 0.0;
		showFades();
	}

	std::vector<engine::VolumePoint> EventDisplay::editedCurve(uint64_t event) const
	{
		const auto fades = m_fades.find(event);
		if (fades == m_fades.end())
			return {};
		std::vector<engine::VolumePoint> curve = sentCurve(event, fades->second.curve);
		if (m_drag != Drag::CurveEditor || event != m_dragEvent || !(fades->second.timeRate > 0.0))
			return curve;
		const auto shown =
			std::find_if(m_events.begin(), m_events.end(), [event](const Shown& each) { return each.id == event; });
		const std::vector<size_t> points = selectedCurvePoints(event, curve);
		if (shown == m_events.end() || points.empty())
			return curve;
		const double height = m_laneTops[shown->lane + 1] - m_laneTops[shown->lane];
		const double dv = height > 0.0 ? -m_dragDy / height : 0.0; // the drag's dy dp, as a fraction of the line
		const double dt = m_dragDx * m_view.scale * fades->second.timeRate; // its dx dp, in clip frames
		const auto fractionOf = [&fades](const engine::VolumePoint& point)
		{ return std::clamp(gain(fades->second.volume) * gain(point.volume) / g_volumeLineTop, 0.0, 1.0); };
		double first = 0.0;
		double last = 0.0;
		double low = 1.0;
		double high = 0.0;
		bool any = false;
		for (const size_t i : points)
		{
			first =
				any ? std::min(first, static_cast<double>(curve[i].position)) : static_cast<double>(curve[i].position);
			last =
				any ? std::max(last, static_cast<double>(curve[i].position)) : static_cast<double>(curve[i].position);
			low = std::min(low, fractionOf(curve[i]));
			high = std::max(high, fractionOf(curve[i]));
			any = true;
		}
		const double span = last - first;
		const double center = (first + last) / 2.0;
		const double scale = high > low ? (high + dv - low) / (high - low) : 1.0;
		for (const size_t i : points)
		{
			engine::VolumePoint& point = curve[i];
			double fraction = fractionOf(point);
			auto position = static_cast<double>(point.position);
			switch (m_curveControl)
			{
			case EditorControl::MoveVertically:
				fraction += dv;
				break;
			case EditorControl::ScaleVertically:
				// From the lowest selected point up, as the automation event editor scales (reference manual p. 876).
				fraction = high > low ? low + ((fraction - low) * scale) : fraction + dv;
				break;
			case EditorControl::TiltLeft:
				fraction += span > 0.0 ? dv * (last - position) / span : dv;
				break;
			case EditorControl::TiltRight:
				fraction += span > 0.0 ? dv * (position - first) / span : dv;
				break;
			case EditorControl::CompressLeft:
				if (span > 0.0 && position < center)
					position = center + ((position - center) * std::max(0.0, (center - first - dt) / (center - first)));
				break;
			case EditorControl::CompressRight:
				if (span > 0.0 && position > center)
					position = center + ((position - center) * std::max(0.0, (last + dt - center) / (last - center)));
				break;
			case EditorControl::Stretch:
				if (span > 0.0)
					position = first + ((position - first) * std::max(0.0, span + dt) / span);
				break;
			case EditorControl::ScaleAbsoluteCenter:
			{
				// Around 0 dB, the line's absolute center (reference manual p. 401).
				const double around = 1.0 / g_volumeLineTop;
				fraction = high > low ? around + ((fraction - around) * scale) : fraction + dv;
				break;
			}
			case EditorControl::ScaleRelativeCenter:
			{
				// Around the selection's own center.
				const double around = (low + high) / 2.0;
				fraction = high > low ? around + ((fraction - around) * scale) : fraction + dv;
				break;
			}
			}
			fraction = std::clamp(fraction, 0.0, 1.0);
			position = std::clamp(position, static_cast<double>(fades->second.offset),
				static_cast<double>(fades->second.offset + fades->second.length));
			point.position = std::llround(position);
			point.volume = std::clamp(engine::volumeDb(fraction * g_volumeLineTop) - fades->second.volume,
				engine::g_minEventVolume, engine::g_maxEventVolume);
		}
		return curve;
	}

	void EventDisplay::placeCurveEditor()
	{
		if (!alive() || m_curveEditor == nullptr)
			return;
		const std::optional<EditorBox> box = curveEditorBox();
		m_curveEditor->SetClass("shown", box.has_value());
		if (box)
		{
			const auto left = static_cast<float>(box->left);
			const auto top = static_cast<float>(box->top);
			const auto width = static_cast<float>(box->right - box->left);
			const auto height = static_cast<float>(box->bottom - box->top);
			m_curveEditor->SetProperty(Rml::PropertyId::Left, Rml::Property(left, Rml::Unit::DP));
			m_curveEditor->SetProperty(Rml::PropertyId::Top, Rml::Property(top, Rml::Unit::DP));
			m_curveEditor->SetProperty(Rml::PropertyId::Width, Rml::Property(width, Rml::Unit::DP));
			m_curveEditor->SetProperty(Rml::PropertyId::Height, Rml::Property(height, Rml::Unit::DP));
		}
	}

	std::optional<VolumeLine> EventDisplay::volumeLine(const Shown& shown) const
	{
		const AudioFades& fades = m_fades.at(shown.id);
		const bool selected = std::binary_search(m_selection.begin(), m_selection.end(), shown.id);
		const double volume = draggedVolume(shown.id);
		const std::vector<engine::VolumePoint> curve = draggedCurve(shown.id);
		// Events at 0 dB without a curve show no line, unless the volume is being dragged.
		const bool dragging = selected && m_drag == Drag::Volume && m_dragMoved;
		if (curve.empty() && volume == 0.0 && !dragging)
			return std::nullopt;
		std::optional<size_t> bend = m_bendShown.first == shown.id ? m_bendShown.second : std::nullopt;
		if (m_drag == Drag::VolumePoint && m_dragEvent == shown.id && m_dragBend)
			bend = m_dragBend;
		return VolumeLine{shown.start, shown.end, fades.timeRate, fades.offset, gain(volume), engine::gainPoints(curve),
			selected, selectedCurvePoints(shown.id, curve), bend};
	}

	void EventDisplay::showVolume(FadeLines::Lane& lane, const Shown& shown) const
	{
		const bool selected = std::binary_search(m_selection.begin(), m_selection.end(), shown.id);
		if (const std::optional<double> fader = faderOf(shown); selected && fader)
			lane.faders.push_back(*fader);
		if (std::optional<VolumeLine> line = volumeLine(shown))
			lane.volumes.push_back(std::move(*line));
	}

	void EventDisplay::showWaveVolumes()
	{
		// The waveforms stay where the events are while a drag moves them, and so do the volumes they're drawn with.
		std::map<uint64_t, VolumeLine> volumes;
		for (const Shown& shown : m_events)
			if (const auto fades = m_fades.find(shown.id); fades != m_fades.end() && fades->second.rate > 0.0)
				if (std::optional<VolumeLine> line = volumeLine(shown))
					volumes[shown.id] = std::move(*line);
		m_waveforms->setVolumes(std::move(volumes));
	}

	void EventDisplay::addVolumeActions()
	{
		// Delete removes the selected curve points rather than events (reference manual p. 400).
		const std::function<void()> deleteEvents = m_actions.at("edit.delete");
		m_actions["edit.delete"] = [this, deleteEvents]
		{
			const auto fades = m_fades.find(m_curveEvent);
			const std::vector<engine::VolumePoint> sent = fades != m_fades.end()
				? sentCurve(m_curveEvent, fades->second.curve)
				: std::vector<engine::VolumePoint>();
			const std::vector<size_t> points = selectedCurvePoints(m_curveEvent, sent);
			if (points.empty())
			{
				deleteEvents();
				return;
			}
			std::vector<engine::VolumePoint> curve;
			for (size_t i = 0; i < sent.size(); ++i)
				if (!std::binary_search(points.begin(), points.end(), i))
					curve.push_back(sent[i]);
			m_curvePoints.clear();
			sendCurve(m_curveEvent, curve);
		};
		// Nudge Left and Right move the selected curve points rather than events (p. 400).
		for (const auto& [action, direction] : {std::pair{"edit.nudgeLeft", -1}, std::pair{"edit.nudgeRight", 1}})
		{
			const std::function<void()> nudgeEvents = m_actions.at(action);
			m_actions[action] = [this, nudgeEvents, direction = direction]
			{
				if (!nudgeCurvePoints(direction))
					nudgeEvents();
			};
		}
		// Remove Volume Curve (reference manual p. 401): in the selection range, else of the selected events.
		m_actions["audio.removeVolumeCurve"] = [this]
		{
			if (m_range && m_range->end > m_range->start)
				edit("range.volumeCurve",
					{{"start", m_range->start}, {"end", m_range->end}, {"tracks", m_range->tracks}});
			else if (const std::vector<uint64_t> events = selectedAudio(); !events.empty())
				edit("event.removeVolumeCurve", {{"events", events}});
		};
	}
}
