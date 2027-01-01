// SPDX-License-Identifier: GPL-3.0-or-later
// The fade display (ui/widgets.h): a fade's curve with the points it is drawn with, which the mouse adds, moves and
// removes, over the waveform of the fade's stretch, and the crossfade display with both events and the splice points
// of their fades (docs/features/fades.md, reference manual pp. 386, 389-393).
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
#include <limits>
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
		// How near the ends of its stretch a splice point can be dragged.
		constexpr double g_spliceGap = 0.01;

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

		// The range of the Envelope process's volumes (reference manual p. 589).
		constexpr double g_envelopeMinVolume = -144.0;
		constexpr size_t g_maxEnvelopePoints = 256;

		struct EnvelopePoint
		{
			double position = 0.0;
			double volume = 0.0;
			double curve = 0.0;
		};

		std::optional<std::vector<EnvelopePoint>> parseEnvelopePoints(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			std::vector<EnvelopePoint> points;
			EnvelopePoint point;
			char first = 0;
			char second = 0;
			while (in >> point.position >> first >> point.volume >> second >> point.curve)
			{
				if (first != ':' || second != ':')
					return std::nullopt;
				points.push_back(point);
			}
			if (!in.eof() || points.size() > g_maxEnvelopePoints)
				return std::nullopt;
			return points;
		}

		std::string formatEnvelopePoints(const std::vector<EnvelopePoint>& points)
		{
			std::ostringstream out;
			out.imbue(std::locale::classic());
			out.precision(std::numeric_limits<double>::max_digits10);
			for (const EnvelopePoint& point : points)
				out << (out.tellp() > 0 ? " " : "") << point.position << ':' << point.volume << ':' << point.curve;
			return out.str();
		}

		// Where a fade's curve is at x through its stretch: straight, or with its two halves stretched from its
		// splice point as the engine plays them (GainRamp::splice); a splice point at 0.5 is straight.
		double splicedThrough(double x, double splice)
		{
			x = std::clamp(x, 0.0, 1.0);
			if (x < splice)
				return 0.5 * x / splice;
			return 0.5 + (0.5 * (x - splice) / (1.0 - splice));
		}

		// The inverse of splicedThrough: where a curve's position is in the display.
		double splicedAt(double position, double splice)
		{
			position = std::clamp(position, 0.0, 1.0);
			if (position <= 0.5)
				return 2.0 * position * splice;
			return splice + (2.0 * (position - 0.5) * (1.0 - splice));
		}

		// A splice point attribute, between 0 and 1; none for anything else.
		std::optional<double> parseSplice(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			double value = 0.0;
			char extra = 0;
			if ((in >> value) && !(in >> extra) && value > 0.0 && value < 1.0)
				return value;
			return std::nullopt;
		}

		// The fade the shape, interpolation and points attributes describe; points that aren't valid are none.
		engine::Fade fadeFromAttributes(
			const std::string& shape, const std::string& interpolation, const std::string& pointsText)
		{
			engine::Json json = {{"shape", shape}, {"interpolation", interpolation}};
			if (std::optional<std::vector<engine::FadePoint>> points = parsePoints(pointsText))
			{
				json["points"] = engine::Json::array();
				for (const engine::FadePoint& point : *points)
					json["points"].push_back({{"position", point.position}, {"gain", point.gain}});
			}
			try
			{
				return engine::fadeFromJson(json);
			}
			catch (const std::invalid_argument&)
			{
				return engine::Fade{}; // an unknown shape or interpolation
			}
		}

		// A canvas element of this tag ("curve" or "waveform", the T it makes) in these classes, the last child of
		// parent.
		template <class T> T* appendCanvas(Rml::Element& parent, const char* tag, const char* classes)
		{
			Rml::XMLAttributes attributes;
			attributes["start"] = 0;
			attributes["end"] = 1;
			attributes["class"] = classes;
			return dynamic_cast<T*>(parent.AppendChild(Rml::Factory::InstanceElement(&parent, tag, tag, attributes)));
		}

		// A fade's line over the stretch from to to of a display, and the volume its faded waveform plays by: the
		// curve in g_curvePieces steps of g_curvePieces frames.
		struct FadeShape
		{
			std::vector<CurvePoint> line;
			VolumeLine volume;
		};

		FadeShape shapeOf(const engine::Fade& fade, double from, double to, double splice, bool in)
		{
			FadeShape shape;
			if (!(to > from))
				return shape;
			shape.volume.start = from;
			shape.volume.end = to;
			shape.volume.rate = static_cast<double>(g_curvePieces) * g_curvePieces / (to - from);
			for (int i = 0; i <= g_curvePieces; ++i)
			{
				const double t = static_cast<double>(i) / g_curvePieces;
				const double through = splicedThrough(t, splice);
				const double gain = engine::fadeGain(fade, in ? through : 1.0 - through);
				shape.line.push_back(
					{from + ((to - from) * t), gain, engine::AutomationShape::Linear, 0.0, false, false});
				shape.volume.points.push_back({static_cast<time::Samples>(i) * g_curvePieces, gain, 0.0});
			}
			return shape;
		}

		// A range attribute, "from:to", in fractions across a display.
		struct Range
		{
			double from = 0.0;
			double to = 0.0;
		};

		std::optional<Range> parseRange(const std::string& text)
		{
			std::istringstream in(text);
			in.imbue(std::locale::classic());
			Range range;
			char colon = 0;
			char extra = 0;
			if (!(in >> range.from >> colon >> range.to) || colon != ':' || (in >> extra))
				return std::nullopt;
			return range;
		}

		// Shows peaks over a range of a display, none without peaks or a range.
		void showPeaks(Waveform* wave, const std::optional<Range>& range, const PeakColumns& peaks)
		{
			if (wave == nullptr)
				return;
			if (!range || !(range->to > range->from) || peaks.low.empty())
				wave->setPeaks({0.0, 0.0}, {});
			else
				wave->setPeaks({range->from, range->to - range->from}, {peaks});
		}

		// <fadedisplay>: the curve of a fade in (fade="in", the default) or out (fade="out") from its shape (shape, a
		// name as audioEvent.setFades takes it) or its points (points, see parsePoints) and interpolation, the points
		// as handles. A press on a point grabs it, elsewhere it adds one there; a drag moves it between its neighbours,
		// and a release outside the display removes it. Each change sets points and sends a "change" event with them
		// as "value"; the release sends "gestureend" when the points differ from those at the press. A disabled display
		// takes no edits. With splice, the splice point of a crossfade's fade: where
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
				m_unfaded = appendCanvas<Waveform>(*this, "waveform", "unfaded");
				m_faded = appendCanvas<Waveform>(*this, "waveform", "faded");
				m_spliceLine = appendCanvas<Curve>(*this, "curve", "splice");
				m_line = appendCanvas<Curve>(*this, "curve", "line");
				m_handles = appendCanvas<Curve>(*this, "curve", "handles");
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
			static constexpr std::array<Rml::EventId, 4> g_events = {
				Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Mouseup, Rml::EventId::Dragend};

			void showPeaks()
			{
				const PeakColumns peaks = parsePeaks(GetAttribute<Rml::String>("peaks", ""));
				for (Waveform* wave : {m_unfaded, m_faded})
					if (wave != nullptr)
						wave->setPeaks({0.0, 1.0}, peaks.low.empty() ? std::vector<PeakColumns>() : std::vector{peaks});
			}

			bool in() const { return GetAttribute<Rml::String>("fade", "in") != "out"; }

			// The splice point from the splice attribute; none without it or with another.
			void readSplice()
			{
				m_splice.reset();
				if (HasAttribute("splice"))
					m_splice = parseSplice(GetAttribute<Rml::String>("splice", ""));
			}

			// The fade from the attributes.
			void read()
			{
				m_fade = fadeFromAttributes(GetAttribute<Rml::String>("shape", "linear"),
					GetAttribute<Rml::String>("interpolation", "spline"), GetAttribute<Rml::String>("points", ""));
				m_grabbed.reset();
			}

			double through(double x) const { return splicedThrough(x, m_splice.value_or(0.5)); }

			// The inverse of through: where a curve's position is in the display.
			double atThrough(double position) const { return splicedAt(position, m_splice.value_or(0.5)); }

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
				FadeShape shape = shapeOf(fade, 0.0, 1.0, m_splice.value_or(0.5), in());
				m_line->setPoints(std::move(shape.line));
				if (m_faded != nullptr)
					m_faded->setVolume(std::move(shape.volume));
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
				else if ((event == Rml::EventId::Mouseup || event == Rml::EventId::Dragend) && m_grabbed)
				{
					release();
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
				m_pressedPoints = formatPoints(m_fade.points);
				m_sentPoints = m_pressedPoints;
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

			// Takes the points the mouse made, and tells the document the drag is over when they differ from those at
			// the press.
			void release()
			{
				if (!m_grabbed)
					return;
				m_fade = playing();
				m_grabbed.reset();
				m_outside = false;
				change();
				show();
				if (m_sentPoints == m_pressedPoints)
					return;
				Rml::Dictionary parameters;
				parameters["value"] = formatPoints(m_fade.points);
				DispatchEvent("gestureend", parameters);
			}

			// Shows the points as they play now and tells the document when they differ from those it was told.
			void change()
			{
				const std::string value = formatPoints(playing().points);
				show();
				if (value == m_sentPoints)
					return;
				m_sentPoints = value;
				m_changing = true;
				SetAttribute("points", value);
				m_changing = false;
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
			std::string m_pressedPoints;     // the points at the press
			std::string m_sentPoints;        // the points the document was told of last
			std::optional<double> m_splice;  // where the curve is halfway, from the splice attribute
			std::optional<size_t> m_grabbed; // the point the mouse holds
			bool m_outside = false;          // the mouse holding it is outside the display: it is removed there
			bool m_changing = false;         // the widget sets its own points attribute
		};

		// <envelopedisplay>: the curve of the Envelope process (reference manual p. 589) from its points (points, see
		// parseEnvelopePoints) and interpolation. A press on a point grabs it, elsewhere it adds one; a drag moves it
		// between its neighbours and vertically across the volume range, and a release outside removes it. Each change
		// sets points and sends a "change" event with them as "value"; the release sends "gestureend" when the points
		// differ from those at the press. A disabled display takes no edits. The curve and the handles are <curve>
		// elements, which the themes style.
		class EnvelopeDisplay final : public Rml::Element
		{
		public:
			explicit EnvelopeDisplay(const Rml::String& tag) : Rml::Element(tag)
			{
				m_line = appendCanvas<Curve>(*this, "curve", "line");
				m_handles = appendCanvas<Curve>(*this, "curve", "handles");
				if (m_handles != nullptr)
					m_handles->setVirginTerritory(true);
				for (const Rml::EventId id : g_events)
					AddEventListener(id, &m_listener);
				read();
				show();
			}

			~EnvelopeDisplay() override
			{
				for (const Rml::EventId id : g_events)
					RemoveEventListener(id, &m_listener);
			}

			EnvelopeDisplay(const EnvelopeDisplay&) = delete;
			EnvelopeDisplay& operator=(const EnvelopeDisplay&) = delete;
			EnvelopeDisplay(EnvelopeDisplay&&) = delete;
			EnvelopeDisplay& operator=(EnvelopeDisplay&&) = delete;

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (m_changing)
					return;
				if (changed.count("points") != 0 || changed.count("interpolation") != 0)
				{
					read();
					show();
				}
			}

		private:
			static constexpr std::array<Rml::EventId, 4> g_events = {
				Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Mouseup, Rml::EventId::Dragend};

			// On the event volume line's scale: 0 dB in the middle, silence at the bottom, g_volumeLineTop at the top.
			static double volumeAt(double y) { return engine::volumeDb(std::clamp(y, 0.0, 1.0) * g_volumeLineTop); }

			static double yAt(double volume)
			{
				const double gain = volume <= g_envelopeMinVolume ? 0.0 : std::pow(10.0, volume / 20.0);
				return std::clamp(gain / g_volumeLineTop, 0.0, 1.0);
			}

			void read()
			{
				m_points =
					parseEnvelopePoints(GetAttribute<Rml::String>("points", "")).value_or(std::vector<EnvelopePoint>{});
				m_interpolation =
					engine::fadeInterpolationFromName(GetAttribute<Rml::String>("interpolation", "linear"))
						.value_or(engine::FadeInterpolation::Linear);
				m_grabbed.reset();
			}

			// The points as they play now: without a grabbed one that is outside the display.
			std::vector<EnvelopePoint> playing() const
			{
				if (m_grabbed && m_outside && m_points.size() > 1)
				{
					std::vector<EnvelopePoint> points = m_points;
					points.erase(points.begin() + static_cast<std::ptrdiff_t>(*m_grabbed));
					return points;
				}
				return m_points;
			}

			void show()
			{
				if (m_line == nullptr || m_handles == nullptr)
					return;
				const std::vector<EnvelopePoint> points = playing();
				const double scale = 1000000.0;
				std::vector<engine::GainPoint> curve;
				curve.reserve(points.size());
				for (const EnvelopePoint& point : points)
					curve.push_back({static_cast<time::Samples>(std::llround(point.position * scale)),
						point.volume <= g_envelopeMinVolume ? 0.0 : std::pow(10.0, point.volume / 20.0), point.curve});
				std::vector<CurvePoint> line;
				for (int i = 0; i <= g_curvePieces; ++i)
				{
					const double x = static_cast<double>(i) / g_curvePieces;
					const double gain = engine::curveGain(curve, x * scale, m_interpolation);
					const double volume = gain > 0.0 ? 20.0 * std::log10(gain) : g_envelopeMinVolume;
					line.push_back({x, yAt(volume), engine::AutomationShape::Linear, 0.0, false, false});
				}
				m_line->setPoints(std::move(line));
				std::vector<CurvePoint> handles;
				handles.reserve(points.size());
				for (size_t i = 0; i < points.size(); ++i)
					handles.push_back({points[i].position, yAt(points[i].volume), engine::AutomationShape::Linear, 0.0,
						m_grabbed == i && !m_outside, true});
				m_handles->setPoints(std::move(handles), true);
			}

			// Where the mouse is, from 0 to 1 across the display left to right and bottom to top, and whether it is
			// inside.
			EnvelopePoint mouse(const Rml::Event& event, bool& inside)
			{
				const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				const double x = (event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F);
				const double y = 1.0 - ((event.GetParameter("mouse_y", 0.0F) - origin.y) / std::max(size.y, 1.0F));
				inside = x >= 0.0 && x <= 1.0 && y >= 0.0 && y <= 1.0;
				return {x, volumeAt(y), 0.0};
			}

			void listen(Rml::Event& event)
			{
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
				else if ((event == Rml::EventId::Mouseup || event == Rml::EventId::Dragend) && m_grabbed)
				{
					release();
				}
			}

			// Grabs the point near the mouse, or adds one there.
			void press(const Rml::Event& event)
			{
				bool inside = false;
				const EnvelopePoint at = mouse(event, inside);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				const float radius =
					g_grabRadius * (GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F);
				m_pressedPoints = formatEnvelopePoints(m_points);
				m_sentPoints = m_pressedPoints;
				m_grabbed.reset();
				m_outside = false;
				for (size_t i = 0; i < m_points.size(); ++i)
					if (std::hypot((m_points[i].position - at.position) * size.x,
							(yAt(m_points[i].volume) - yAt(at.volume)) * size.y) <= radius)
						m_grabbed = i;
				if (!m_grabbed && inside && m_points.size() < g_maxEnvelopePoints)
				{
					const double position = std::clamp(at.position, 0.0, 1.0);
					auto next = std::lower_bound(m_points.begin(), m_points.end(), position,
						[](const EnvelopePoint& point, double p) { return point.position < p; });
					next = m_points.insert(next, {position, at.volume, 0.0});
					m_grabbed = static_cast<size_t>(next - m_points.begin());
				}
				if (m_grabbed)
					change();
			}

			// Moves the grabbed point to the mouse, between its neighbours.
			void move(const Rml::Event& event)
			{
				bool inside = false;
				const EnvelopePoint at = mouse(event, inside);
				const size_t index = m_grabbed.value_or(0);
				const double low = index > 0 ? m_points[index - 1].position : 0.0;
				const double high = index + 1 < m_points.size() ? m_points[index + 1].position : 1.0;
				m_points[index].position = std::clamp(at.position, low, high);
				m_points[index].volume = at.volume;
				m_outside = !inside;
				change();
			}

			// Takes the points the mouse made, and tells the document the drag is over when they differ from those at
			// the press.
			void release()
			{
				if (!m_grabbed)
					return;
				m_points = playing();
				m_grabbed.reset();
				m_outside = false;
				change();
				show();
				if (m_sentPoints == m_pressedPoints)
					return;
				Rml::Dictionary parameters;
				parameters["value"] = formatEnvelopePoints(m_points);
				DispatchEvent("gestureend", parameters);
			}

			// Shows the points as they play now and tells the document when they differ from those it was told.
			void change()
			{
				const std::string value = formatEnvelopePoints(playing());
				show();
				if (value == m_sentPoints)
					return;
				m_sentPoints = value;
				m_changing = true;
				SetAttribute("points", value);
				m_changing = false;
				Rml::Dictionary parameters;
				parameters["value"] = value;
				DispatchEvent(Rml::EventId::Change, parameters);
			}

			widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
			Curve* m_line = nullptr;
			Curve* m_handles = nullptr;
			std::vector<EnvelopePoint> m_points;
			engine::FadeInterpolation m_interpolation = engine::FadeInterpolation::Linear;
			std::string m_pressedPoints;     // the points at the press
			std::string m_sentPoints;        // the points the document was told of last
			std::optional<size_t> m_grabbed; // the point the mouse holds
			bool m_outside = false;          // the mouse holding it is outside the display: it is removed there
			bool m_changing = false;         // the widget sets its own points attribute
		};

		// <crossfadedisplay>: the two events of a crossfade in one display (reference manual pp. 389-393): the event
		// fading out up to the end of the crossfade area and the event fading in from its start, each as it is in a
		// <waveform class="unfaded"> and as its fade plays it in a <waveform class="faded">, the fades' curves over
		// them, and the area where the events overlap shaded in a <div class="area">. Each fade has four handles
		// (a <curve class="handles out"> or "handles in", the splice point's first): the splice point's (the
		// Overlap control, at the top of its dashed <curve class="splice">), the middle one on the curve at the
		// splice point (which moves the fade), the length handle at the far end of the fade's stretch at the top
		// (which resizes the fade without moving its splice point) and the resize handle at its other end at the
		// bottom, at the crossfade area's edge (which resizes the area and moves the splice point with it). Everything
		// is given in fractions across the display, left to right, so that the document can zoom it: area, the
		// crossfade area; out-span and in-span, the parts of the events shown; out-fade and in-fade, the stretches
		// the fades play over, each "from:to"; out-splice and in-splice, the splice points through their stretches,
		// between 0 and 1; out-peaks and in-peaks, the waveforms of the spans as a <fadedisplay> has its peaks; and
		// the curves, as a <fadedisplay> has them: out-shape, out-interpolation and out-points, in-shape,
		// in-interpolation and in-points. A drag of a handle sends "change" with its "kind" ("splice", "middle",
		// "length" or "resize"), the "side" ("in" or "out"), "value", where the handle is across the display, "start",
		// where the handle was when it was grabbed, and "final", true when the mouse is released. A splice point's drag
		// also sets its attribute, and its "value" is the new splice point; the middle and resize handles send only
		// the final change, and show where the mouse holds them until then, while the document makes of the others
		// what it likes by setting the attributes.
		class CrossfadeDisplay final : public Rml::Element
		{
		public:
			explicit CrossfadeDisplay(const Rml::String& tag) : Rml::Element(tag)
			{
				Rml::XMLAttributes attributes;
				attributes["class"] = "area";
				m_area = AppendChild(Rml::Factory::InstanceElement(this, "div", "div", attributes));
				m_out.in = false;
				m_in.in = true;
				for (Side* side : {&m_out, &m_in})
				{
					side->unfaded = appendCanvas<Waveform>(*this, "waveform", side->in ? "unfaded in" : "unfaded out");
					side->faded = appendCanvas<Waveform>(*this, "waveform", side->in ? "faded in" : "faded out");
				}
				for (Side* side : {&m_out, &m_in})
				{
					side->spliceLine = appendCanvas<Curve>(*this, "curve", side->in ? "splice in" : "splice out");
					side->line = appendCanvas<Curve>(*this, "curve", side->in ? "line in" : "line out");
					side->handles = appendCanvas<Curve>(*this, "curve", side->in ? "handles in" : "handles out");
					if (side->handles != nullptr)
						side->handles->setVirginTerritory(true);
				}
				for (const Rml::EventId id : g_events)
					AddEventListener(id, &m_listener);
				show();
			}

			~CrossfadeDisplay() override
			{
				for (const Rml::EventId id : g_events)
					RemoveEventListener(id, &m_listener);
			}

			CrossfadeDisplay(const CrossfadeDisplay&) = delete;
			CrossfadeDisplay& operator=(const CrossfadeDisplay&) = delete;
			CrossfadeDisplay(CrossfadeDisplay&&) = delete;
			CrossfadeDisplay& operator=(CrossfadeDisplay&&) = delete;

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (m_changing)
					return;
				for (const auto& [name, value] : changed)
					if (name == "area" || name.rfind("in-", 0) == 0 || name.rfind("out-", 0) == 0)
					{
						read();
						show();
						return;
					}
			}

		private:
			static constexpr std::array<Rml::EventId, 3> g_events = {
				Rml::EventId::Mousedown, Rml::EventId::Drag, Rml::EventId::Dragend};

			// One of the two fades and its event.
			struct Side
			{
				bool in = false;
				engine::Fade fade;
				Range stretch;
				std::optional<Range> span;
				double splice = 0.5;
				Waveform* unfaded = nullptr;
				Waveform* faded = nullptr;
				Curve* spliceLine = nullptr;
				Curve* line = nullptr;
				Curve* handles = nullptr;

				const char* name() const { return in ? "in" : "out"; }
				// Where the splice point is across the display.
				double spliceAt() const { return stretch.from + (splice * (stretch.to - stretch.from)); }
			};

			// The four handles of a fade, in the order a press prefers them where they lie on each other.
			enum class Kind : uint8_t
			{
				Splice,
				Length,
				Resize,
				Middle
			};
			static constexpr std::array<Kind, 4> g_kinds = {Kind::Splice, Kind::Length, Kind::Resize, Kind::Middle};

			static const char* kindName(Kind kind)
			{
				switch (kind)
				{
				case Kind::Splice:
					return "splice";
				case Kind::Length:
					return "length";
				case Kind::Resize:
					return "resize";
				case Kind::Middle:
					return "middle";
				}
				return "";
			}

			// Where a handle is: across the display, and its height from 0 at the bottom to 1 at the top. A fade out's
			// length handle is at the start of its stretch, its resize handle at the area's end; a fade in's the other
			// way round.
			static CurvePoint handleAt(const Side& side, Kind kind, bool grabbed)
			{
				double x = side.spliceAt();
				double y = 1.0;
				switch (kind)
				{
				case Kind::Splice:
					break;
				case Kind::Middle:
					y = engine::fadeGain(side.fade, 0.5);
					break;
				case Kind::Length:
					x = side.in ? side.stretch.to : side.stretch.from;
					break;
				case Kind::Resize:
					x = side.in ? side.stretch.from : side.stretch.to;
					y = 0.0;
					break;
				}
				return {x, y, engine::AutomationShape::Linear, 0.0, grabbed, false};
			}

			std::string attribute(const Side& side, const char* what, const char* fallback = "") const
			{
				return GetAttribute<Rml::String>(std::string(side.name()) + "-" + what, fallback);
			}

			void read()
			{
				m_areaRange = parseRange(GetAttribute<Rml::String>("area", ""));
				for (Side* side : {&m_out, &m_in})
				{
					side->fade = fadeFromAttributes(attribute(*side, "shape", "linear"),
						attribute(*side, "interpolation", "spline"), attribute(*side, "points"));
					side->stretch = parseRange(attribute(*side, "fade")).value_or(Range{});
					side->span = parseRange(attribute(*side, "span"));
					side->splice = parseSplice(attribute(*side, "splice")).value_or(0.5);
					const PeakColumns peaks = parsePeaks(attribute(*side, "peaks"));
					showPeaks(side->unfaded, side->span, peaks);
					showPeaks(side->faded, side->span, peaks);
				}
			}

			void show()
			{
				if (m_area != nullptr)
				{
					const Range range = m_areaRange.value_or(Range{});
					m_area->SetProperty(Rml::PropertyId::Left,
						Rml::Property(static_cast<float>(range.from * 100.0), Rml::Unit::PERCENT));
					m_area->SetProperty(Rml::PropertyId::Width,
						Rml::Property(
							static_cast<float>(std::max(range.to - range.from, 0.0) * 100.0), Rml::Unit::PERCENT));
				}
				for (Side* side : {&m_out, &m_in})
				{
					if (side->line == nullptr || side->handles == nullptr || side->spliceLine == nullptr)
						continue;
					FadeShape shape = shapeOf(side->fade, side->stretch.from, side->stretch.to, side->splice, side->in);
					const bool fades = !shape.line.empty();
					side->line->setPoints(std::move(shape.line));
					if (side->faded != nullptr)
						side->faded->setVolume(std::move(shape.volume));
					std::vector<CurvePoint> splice;
					std::vector<CurvePoint> handle;
					if (fades)
					{
						const double at = side->spliceAt();
						splice.push_back({at, 0.0, engine::AutomationShape::Linear, 0.0, false, false});
						splice.push_back({at, 1.0, engine::AutomationShape::Linear, 0.0, false, false});
						for (const Kind kind : g_kinds)
						{
							const bool grabbed = m_grabbed == side && m_kind == kind;
							CurvePoint point = handleAt(*side, kind, grabbed);
							// The mouse holds a handle that only the document's answer to the drop moves.
							if (grabbed && (kind == Kind::Middle || kind == Kind::Resize))
								point.position += m_shift;
							handle.push_back(point);
						}
					}
					side->spliceLine->setPoints(std::move(splice), false, true);
					side->handles->setPoints(std::move(handle), true);
				}
			}

			// Where the mouse is across the display, from 0 to 1 left to right.
			double mouseX(const Rml::Event& event)
			{
				const Rml::Vector2f origin = GetAbsoluteOffset(Rml::BoxArea::Content);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				return (event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F);
			}

			void listen(Rml::Event& event)
			{
				if (event == Rml::EventId::Mousedown && event.GetParameter("button", 0) == 0)
				{
					press(event);
				}
				else if (event == Rml::EventId::Drag && m_grabbed != nullptr)
				{
					move(event, false);
				}
				else if (event == Rml::EventId::Dragend && m_grabbed != nullptr)
				{
					move(event, true);
					m_grabbed = nullptr;
					m_shift = 0.0;
					show();
				}
			}

			// Grabs the handle nearest to the mouse, if one is near enough.
			void press(const Rml::Event& event)
			{
				const double x = mouseX(event);
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
				const float scale = GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
				const double y = 1.0 -
					((event.GetParameter("mouse_y", 0.0F) - GetAbsoluteOffset(Rml::BoxArea::Content).y) /
						std::max(size.y, 1.0F));
				double nearest = g_grabRadius * scale;
				m_grabbed = nullptr;
				for (Side* side : {&m_out, &m_in})
				{
					if (side->stretch.to <= side->stretch.from)
						continue;
					for (const Kind kind : g_kinds)
					{
						const CurvePoint handle = handleAt(*side, kind, false);
						const double distance = std::hypot((x - handle.position) * size.x, (y - handle.value) * size.y);
						if (distance < nearest)
						{
							nearest = distance;
							m_grabbed = side;
							m_kind = kind;
							m_started = handle.position;
							m_pressed = x;
						}
					}
				}
				m_shift = 0.0;
				if (m_grabbed != nullptr)
					show();
			}

			// Moves the grabbed handle with the mouse and tells the document: a splice point moves along its stretch,
			// the others are the document's to move, or only on the final change.
			void move(const Rml::Event& event, bool last)
			{
				Side& side = *m_grabbed;
				const double x = mouseX(event);
				Rml::Dictionary parameters;
				parameters["side"] = Rml::String(side.name());
				parameters["kind"] = Rml::String(kindName(m_kind));
				parameters["final"] = last;
				parameters["start"] = m_started;
				if (m_kind == Kind::Splice)
				{
					const double length = side.stretch.to - side.stretch.from;
					side.splice = std::clamp((x - side.stretch.from) / length, g_spliceGap, 1.0 - g_spliceGap);
					std::ostringstream text;
					text.imbue(std::locale::classic());
					text.precision(9);
					text << side.splice;
					m_changing = true;
					SetAttribute(std::string(side.name()) + "-splice", text.str());
					m_changing = false;
					parameters["value"] = side.splice;
				}
				else
				{
					m_shift = x - m_pressed;
					parameters["value"] = m_started + m_shift;
				}
				show();
				if (m_kind == Kind::Splice || m_kind == Kind::Length || last)
					DispatchEvent(Rml::EventId::Change, parameters);
			}

			widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
			Rml::Element* m_area = nullptr;
			std::optional<Range> m_areaRange;
			Side m_out;
			Side m_in;
			Side* m_grabbed = nullptr;  // the side whose handle the mouse holds
			Kind m_kind = Kind::Splice; // which of its handles
			double m_started = 0.0;     // where the handle was across the display when it was grabbed
			double m_pressed = 0.0;     // where the mouse was then
			double m_shift = 0.0; // how far the mouse has dragged it since, for handles the document moves on release
			bool m_changing = false; // the widget sets its own splice attribute
		};
	}

	void registerFadeWidgets(RmlUi& rmlui)
	{
		rmlui.registerElement<FadeDisplay>("fadedisplay");
		rmlui.registerElement<EnvelopeDisplay>("envelopedisplay");
		rmlui.registerElement<CrossfadeDisplay>("crossfadedisplay");
	}
}
