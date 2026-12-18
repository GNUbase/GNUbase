// SPDX-License-Identifier: GPL-3.0-or-later
// The fade display (ui/widgets.h): a fade's curve with the points it is drawn with, which the mouse adds, moves and
// removes, over the waveform of the fade's stretch (docs/features/fades.md, reference manual pp. 386, 390).
#include "ui/widgets.h"

#include "engine/audio/fades.h"
#include "engine/document/serialize.h"
#include "ui/canvas.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <locale>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		// How close to each other and to the ends of the fade points may come: they rise strictly inside it.
		constexpr double g_pointGap = 1e-4;
		// How near a point, in dp, a press grabs it rather than adding one.
		constexpr float g_grabRadius = 6.0F;
		// How many pieces the curve is drawn with.
		constexpr int g_curvePieces = 128;

		// Points as the points attribute has them: "position:gain" pairs separated by spaces; nothing if one isn't.
		std::optional<std::vector<engine::FadePoint>> parsePoints(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			std::vector<engine::FadePoint> points;
			engine::FadePoint point;
			char colon = 0;
			while (in >> point.position >> colon >> point.gain)
			{
				if (colon != ':')
					return std::nullopt;
				points.push_back(point);
			}
			if (!in.eof() || !engine::validFadePoints(points))
				return std::nullopt;
			return points;
		}

		// Peak columns as the peaks attribute has them: "low:high" pairs separated by spaces, from -32767 to 32767.
		PeakColumns parsePeaks(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			PeakColumns peaks;
			int low = 0;
			int high = 0;
			char colon = 0;
			while (in >> low >> colon >> high && colon == ':')
			{
				peaks.low.push_back(static_cast<int16_t>(std::clamp(low, -32767, 32767)));
				peaks.high.push_back(static_cast<int16_t>(std::clamp(high, -32767, 32767)));
			}
			return peaks;
		}

		std::string formatPoints(const std::vector<engine::FadePoint>& points)
		{
			std::ostringstream out;
			out.imbue(std::locale::classic());
			out.precision(9);
			for (const engine::FadePoint& point : points)
				out << (out.tellp() > 0 ? " " : "") << point.position << ':' << point.gain;
			return out.str();
		}

		// <fadedisplay>: the curve of a fade in (fade="in", the default) or out (fade="out") from its shape (shape, a
		// name as audioEvent.setFades takes it) or its points (points, see parsePoints) and interpolation, the points
		// as handles. A press on a point grabs it, elsewhere it adds one there; a drag moves it between its neighbours,
		// and a release outside the display removes it. Each change sets points and sends a "change" event with them
		// as "value". A disabled display takes no edits. With splice, the splice point of a crossfade's fade: where
		// its curve is halfway, the curve and faded waveform stretch around it as the engine plays them, and a dashed
		// <curve class="splice"> marks it (reference manual pp. 390-392). The curve and the handles are <curve>
		// elements, which the themes style. Behind them, peaks (see parsePeaks) are the waveform of the fade's stretch:
		// as it is in a <waveform class="unfaded">, which the style sheets draw lighter, and as the fade plays it in a
		// <waveform class="faded"> (p. 386).
		class FadeDisplay final : public Rml::Element
		{
		public:
			explicit FadeDisplay(const Rml::String& tag) : Rml::Element(tag)
			{
				m_unfaded = appendWaveform("unfaded");
				m_faded = appendWaveform("faded");
				m_spliceLine = appendCurve("splice");
				m_line = appendCurve("line");
				m_handles = appendCurve("handles");
				if (m_handles != nullptr)
					m_handles->setVirginTerritory(true); // no line from the first handle or after the last one
				for (const Rml::EventId id : g_events)
					AddEventListener(id, &m_listener);
				show();
			}

			~FadeDisplay() override
			{
				for (const Rml::EventId id : g_events)
					RemoveEventListener(id, &m_listener);
			}

			FadeDisplay(const FadeDisplay&) = delete;
			FadeDisplay& operator=(const FadeDisplay&) = delete;
			FadeDisplay(FadeDisplay&&) = delete;
			FadeDisplay& operator=(FadeDisplay&&) = delete;

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (m_changing)
					return;
				if (changed.count("peaks") != 0)
					showPeaks();
				if (changed.count("splice") != 0)
				{
					readSplice();
					show();
					return;
				}
				for (const char* name : {"fade", "shape", "points", "interpolation"})
					if (changed.count(name) != 0)
					{
						read();
						show();
						return;
					}
			}

		private:
			static constexpr std::array<Rml::EventId, 3> g_events = {
				Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Dragend};

			Curve* appendCurve(const char* name)
			{
				Rml::XMLAttributes attributes;
				attributes["start"] = 0;
				attributes["end"] = 1;
				attributes["class"] = name;
				return dynamic_cast<Curve*>(
					AppendChild(Rml::Factory::InstanceElement(this, "curve", "curve", attributes)));
			}

			Waveform* appendWaveform(const char* name)
			{
				Rml::XMLAttributes attributes;
				attributes["start"] = 0;
				attributes["end"] = 1;
				attributes["class"] = name;
				return dynamic_cast<Waveform*>(
					AppendChild(Rml::Factory::InstanceElement(this, "waveform", "waveform", attributes)));
			}

			void showPeaks()
			{
				const PeakColumns peaks = parsePeaks(GetAttribute<Rml::String>("peaks", ""));
				for (Waveform* wave : {m_unfaded, m_faded})
					if (wave != nullptr)
						wave->setPeaks({0.0, 1.0}, peaks.low.empty() ? std::vector<PeakColumns>() : std::vector{peaks});
			}

			bool in() const { return GetAttribute<Rml::String>("fade", "in") != "out"; }

			// The splice point from the splice attribute, between 0 and 1; none without it or with another.
			void readSplice()
			{
				m_splice.reset();
				if (!HasAttribute("splice"))
					return;
				std::istringstream in(GetAttribute<Rml::String>("splice", ""));
				in.imbue(std::locale::classic());
				double value = 0.0;
				char extra = 0;
				if ((in >> value) && !(in >> extra) && value > 0.0 && value < 1.0)
					m_splice = value;
			}

			// The fade from the attributes; points that aren't valid are none.
			void read()
			{
				engine::Json json = {{"shape", GetAttribute<Rml::String>("shape", "linear")},
					{"interpolation", GetAttribute<Rml::String>("interpolation", "spline")}};
				if (std::optional<std::vector<engine::FadePoint>> points =
						parsePoints(GetAttribute<Rml::String>("points", "")))
				{
					json["points"] = engine::Json::array();
					for (const engine::FadePoint& point : *points)
						json["points"].push_back({{"position", point.position}, {"gain", point.gain}});
				}
				try
				{
					m_fade = engine::fadeFromJson(json);
				}
				catch (const std::invalid_argument&)
				{
					m_fade = engine::Fade{}; // an unknown shape or interpolation
				}
				m_grabbed.reset();
			}

			// Where a fade's curve is at x through its stretch: straight, or with its two halves stretched from its
			// splice point as the engine plays it (GainRamp::splice).
			double through(double x) const
			{
				x = std::clamp(x, 0.0, 1.0);
				if (!m_splice)
					return x;
				const double splice = *m_splice;
				if (x < splice)
					return 0.5 * x / splice;
				return 0.5 + (0.5 * (x - splice) / (1.0 - splice));
			}

			// The inverse of through: where a curve's position is in the display.
			double atThrough(double position) const
			{
				position = std::clamp(position, 0.0, 1.0);
				if (!m_splice)
					return position;
				const double splice = *m_splice;
				if (position <= 0.5)
					return 2.0 * position * splice;
				return splice + (2.0 * (position - 0.5) * (1.0 - splice));
			}

			// The curve's argument at x through the display, left to right: the fade in's or, backwards, the fade
			// out's.
			double argument(double x) const
			{
				const double curvePosition = through(x);
				return in() ? curvePosition : 1.0 - curvePosition;
			}

			// The points as they play now: without a grabbed one that is outside the display.
			engine::Fade playing() const
			{
				engine::Fade fade = m_fade;
				if (m_grabbed && m_outside)
					fade.points.erase(fade.points.begin() + static_cast<std::ptrdiff_t>(*m_grabbed));
				return fade;
			}

			// A point in the display, from 0 to 1 left to right and bottom to top, as the fade's position and gain.
			engine::FadePoint shown(const engine::FadePoint& point) const
			{
				return {atThrough(in() ? point.position : 1.0 - point.position), point.gain};
			}

			// A point in the display as the curve's position and gain.
			engine::FadePoint curvePosition(const engine::FadePoint& point) const
			{
				return {argument(point.position), point.gain};
			}

			void show()
			{
				if (m_line == nullptr || m_handles == nullptr)
					return;
				const engine::Fade fade = playing();
				std::vector<CurvePoint> line;
				// The faded waveform's volume: the curve in g_curvePieces steps of g_curvePieces frames.
				VolumeLine volume;
				volume.end = 1.0;
				volume.rate = static_cast<double>(g_curvePieces) * g_curvePieces;
				for (int i = 0; i <= g_curvePieces; ++i)
				{
					const double x = static_cast<double>(i) / g_curvePieces;
					const double gain = engine::fadeGain(fade, argument(x));
					line.push_back({x, gain, engine::AutomationShape::Linear, 0.0, false, false});
					volume.points.push_back({static_cast<time::Samples>(i) * g_curvePieces, gain, 0.0});
				}
				m_line->setPoints(std::move(line));
				if (m_faded != nullptr)
					m_faded->setVolume(std::move(volume));
				if (m_spliceLine != nullptr)
				{
					std::vector<CurvePoint> splice;
					if (m_splice)
					{
						splice.push_back({*m_splice, 0.0, engine::AutomationShape::Linear, 0.0, false, false});
						splice.push_back({*m_splice, 1.0, engine::AutomationShape::Linear, 0.0, false, false});
					}
					m_spliceLine->setPoints(std::move(splice), false, true);
				}
				std::vector<CurvePoint> handles;
				for (size_t i = 0; i < fade.points.size(); ++i)
				{
					const engine::FadePoint at = shown(fade.points[i]);
					// Each a terminator: handles only, the line is the other curve's.
					handles.push_back({at.position, at.gain, engine::AutomationShape::Linear, 0.0,
						m_grabbed == i && !m_outside, true});
				}
				std::sort(handles.begin(), handles.end(),
					[](const CurvePoint& a, const CurvePoint& b) { return a.position < b.position; });
				m_handles->setPoints(std::move(handles), true);
			}

			// Where the mouse is, from 0 to 1 across the display left to right and bottom to top, and whether it is
			// inside.
			engine::FadePoint mouse(const Rml::Event& event, bool& inside)
			{
				const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				const double x = (event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F);
				const double y = 1.0 - ((event.GetParameter("mouse_y", 0.0F) - origin.y) / std::max(size.y, 1.0F));
				inside = x >= 0.0 && x <= 1.0 && y >= 0.0 && y <= 1.0;
				return {x, y};
			}

			void listen(Rml::Event& event)
			{
				// A disabled display takes no edits (the crossfade editor's equal power mode).
				if (HasAttribute("disabled"))
				{
					m_grabbed.reset();
					m_outside = false;
					return;
				}
				if (event == Rml::EventId::Mousedown && event.GetParameter("button", 0) == 0)
				{
					press(event);
				}
				else if (event == Rml::EventId::Drag && m_grabbed)
				{
					move(event);
				}
				else if (event == Rml::EventId::Dragend && m_grabbed)
				{
					move(event);
					m_fade = playing();
					m_grabbed.reset();
					m_outside = false;
					show();
				}
			}

			// Grabs the point near the mouse, or adds one there.
			void press(const Rml::Event& event)
			{
				bool inside = false;
				const engine::FadePoint at = mouse(event, inside);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				const float radius =
					g_grabRadius * (GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F);
				m_grabbed.reset();
				m_outside = false;
				for (size_t i = 0; i < m_fade.points.size(); ++i)
				{
					const engine::FadePoint point = shown(m_fade.points[i]);
					if (std::hypot((point.position - at.position) * size.x, (point.gain - at.gain) * size.y) <= radius)
						m_grabbed = i;
				}
				if (!m_grabbed && inside && m_fade.points.size() < engine::g_maxFadePoints)
				{
					const double position = std::clamp(curvePosition(at).position, g_pointGap, 1.0 - g_pointGap);
					auto next = std::lower_bound(m_fade.points.begin(), m_fade.points.end(), position,
						[](const engine::FadePoint& point, double p) { return point.position < p; });
					const bool clear = (next == m_fade.points.end() || next->position - position >= g_pointGap) &&
						(next == m_fade.points.begin() || position - std::prev(next)->position >= g_pointGap);
					if (clear)
					{
						next = m_fade.points.insert(next, {position, std::clamp(at.gain, 0.0, 1.0)});
						m_grabbed = static_cast<size_t>(next - m_fade.points.begin());
					}
				}
				if (m_grabbed)
					change();
			}

			// Moves the grabbed point to the mouse, between its neighbours.
			void move(const Rml::Event& event)
			{
				bool inside = false;
				const engine::FadePoint at = mouse(event, inside);
				const size_t index = m_grabbed.value_or(0);
				std::vector<engine::FadePoint>& points = m_fade.points;
				const double low = (index > 0 ? points[index - 1].position : 0.0) + g_pointGap;
				const double high = (index + 1 < points.size() ? points[index + 1].position : 1.0) - g_pointGap;
				points[index] = {
					std::clamp(curvePosition(at).position, low, std::max(low, high)), std::clamp(at.gain, 0.0, 1.0)};
				m_outside = !inside;
				change();
			}

			// Shows the points as they play now and tells the document.
			void change()
			{
				const std::string value = formatPoints(playing().points);
				m_changing = true;
				SetAttribute("points", value);
				m_changing = false;
				show();
				Rml::Dictionary parameters;
				parameters["value"] = value;
				DispatchEvent(Rml::EventId::Change, parameters);
			}

			widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
			Waveform* m_unfaded = nullptr;
			Waveform* m_faded = nullptr;
			Curve* m_spliceLine = nullptr;
			Curve* m_line = nullptr;
			Curve* m_handles = nullptr;
			engine::Fade m_fade;
			std::optional<double> m_splice;  // where the curve is halfway, from the splice attribute
			std::optional<size_t> m_grabbed; // the point the mouse holds
			bool m_outside = false;          // the mouse holding it is outside the display: it is removed there
			bool m_changing = false;         // the widget sets its own points attribute
		};
	}

	void registerFadeWidgets(RmlUi& rmlui)
	{
		rmlui.registerElement<FadeDisplay>("fadedisplay");
	}
}
