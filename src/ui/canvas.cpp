// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/canvas.h"

#include "engine/audio/automation.h"
#include "engine/audio/fades.h"
#include "ui/rmlui.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/FontEngineInterface.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/PropertyDefinition.h>
#include <RmlUi/Core/RenderManager.h>
#include <RmlUi/Core/StyleSheetSpecification.h>
#include <RmlUi/Core/StyleSheetTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using Colour = Rml::ColourbPremultiplied;

		// A rectangle from (x0, y0) to (x1, y1).
		void quad(Rml::Mesh& mesh, float x0, float y0, float x1, float y1, Colour colour)
		{
			const auto base = static_cast<int>(mesh.vertices.size());
			mesh.vertices.push_back({{x0, y0}, colour, {}});
			mesh.vertices.push_back({{x1, y0}, colour, {}});
			mesh.vertices.push_back({{x1, y1}, colour, {}});
			mesh.vertices.push_back({{x0, y1}, colour, {}});
			mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
		}

		// A diamond around (x, y), half wide and high either side.
		void diamond(Rml::Mesh& mesh, float x, float y, float half, Colour colour)
		{
			const auto base = static_cast<int>(mesh.vertices.size());
			mesh.vertices.push_back({{x, y - half}, colour, {}});
			mesh.vertices.push_back({{x + half, y}, colour, {}});
			mesh.vertices.push_back({{x, y + half}, colour, {}});
			mesh.vertices.push_back({{x - half, y}, colour, {}});
			mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
		}

		// A rectangle filled with body inside an outline of the given width, or, too small for both, the outline's
		// colour only.
		void outlined(Rml::Mesh& mesh, float x0, float y0, float x1, float y1, Colour body, Colour outline, float width)
		{
			if (width <= 0.0F || x1 - x0 <= 2.0F * width || y1 - y0 <= 2.0F * width)
			{
				if (const Colour colour = width <= 0.0F ? body : outline; colour.alpha != 0)
					quad(mesh, x0, y0, x1, y1, colour);
				return;
			}
			// The outline as a ring: the outer corners, then the inner ones, two triangles per side.
			const auto base = static_cast<int>(mesh.vertices.size());
			const std::array<Rml::Vector2f, 8> corners{Rml::Vector2f{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1},
				{x0 + width, y0 + width}, {x1 - width, y0 + width}, {x1 - width, y1 - width}, {x0 + width, y1 - width}};
			for (const Rml::Vector2f& corner : corners)
				mesh.vertices.push_back({corner, outline, {}});
			for (int side = 0; side < 4; ++side)
			{
				const int next = (side + 1) % 4;
				mesh.indices.insert(mesh.indices.end(),
					{base + side, base + next, base + 4 + next, base + side, base + 4 + next, base + 4 + side});
			}
			if (body.alpha != 0) // a transparent body, as at an event opacity of 0, adds nothing
				quad(mesh, x0 + width, y0 + width, x1 - width, y1 - width, body);
		}

		// A rectangle as outlined() draws it, with corners rounded by a radius: the body as a fan inside the outline's
		// ring. Without room for the radius the corners take what there is.
		void rounded(Rml::Mesh& mesh, float x0, float y0, float x1, float y1, Colour body, Colour outline, float width,
			float radius)
		{
			radius = std::min({radius, (x1 - x0) / 2.0F, (y1 - y0) / 2.0F});
			const float line = outline.alpha == 0 ? 0.0F : width;
			if (radius < 1.0F || x1 - x0 <= 2.0F * line || y1 - y0 <= 2.0F * line)
			{
				outlined(mesh, x0, y0, x1, y1, body, outline, width);
				return;
			}
			constexpr int steps = 4; // per corner
			constexpr int points = 4 * (steps + 1);
			const std::array<Rml::Vector2f, 4> centres{Rml::Vector2f{x0 + radius, y0 + radius},
				{x1 - radius, y0 + radius}, {x1 - radius, y1 - radius}, {x0 + radius, y1 - radius}};
			// The corners' points clockwise from the left edge, a distance inside the rectangle's edges.
			const auto contour = [&](float inside, Colour colour)
			{
				const auto base = static_cast<int>(mesh.vertices.size());
				const float r = std::max(radius - inside, 0.0F);
				for (size_t corner = 0; corner < centres.size(); ++corner)
					for (int step = 0; step <= steps; ++step)
					{
						const double angle = 3.14159265358979323846 *
							(1.0 + ((static_cast<double>(corner) + (static_cast<double>(step) / steps)) / 2.0));
						// Where the outline is wider than the radius, the inner corner is the edges' own.
						const float shift = std::max(inside - radius, 0.0F);
						const Rml::Vector2f& centre = centres.at(corner);
						const float dx = corner == 0 || corner == 3 ? shift : -shift;
						const float dy = corner < 2 ? shift : -shift;
						mesh.vertices.push_back(
							{Rml::Vector2f{centre.x + dx + (r * static_cast<float>(std::cos(angle))),
								 centre.y + dy + (r * static_cast<float>(std::sin(angle)))},
								colour, {}});
					}
				return base;
			};
			if (body.alpha != 0)
			{
				const int base = contour(line, body);
				for (int i = 1; i < points - 1; ++i)
					mesh.indices.insert(mesh.indices.end(), {base, base + i, base + i + 1});
			}
			if (line <= 0.0F)
				return;
			const int outer = contour(0.0F, outline);
			const int inner = contour(line, outline);
			for (int i = 0; i < points; ++i)
			{
				const int next = (i + 1) % points;
				mesh.indices.insert(
					mesh.indices.end(), {outer + i, outer + next, inner + next, outer + i, inner + next, inner + i});
			}
		}

		// A filled ellipse around (x, y) with radii rx and ry, as a twelve-sided polygon.
		void ellipse(Rml::Mesh& mesh, float x, float y, float rx, float ry, Colour colour)
		{
			constexpr int segments = 12;
			const auto base = static_cast<int>(mesh.vertices.size());
			for (int i = 0; i < segments; ++i)
			{
				const double angle = (2.0 * 3.14159265358979323846 * i) / segments;
				mesh.vertices.push_back({Rml::Vector2f{static_cast<float>(x + (rx * std::cos(angle))),
											 static_cast<float>(y + (ry * std::sin(angle)))},
					colour, {}});
			}
			for (int i = 1; i < segments - 1; ++i)
				mesh.indices.insert(mesh.indices.end(), {base, base + i, base + i + 1});
		}

		// A horizontal line a whole number of pixels high, its top edge on a whole pixel, centred on y.
		void horizontal(Rml::Mesh& mesh, float x0, float x1, float y, float width, Colour colour)
		{
			if (x1 <= x0 || width <= 0.0F || colour.alpha == 0)
				return;
			const float top = std::round(y - (width / 2.0F));
			quad(mesh, x0, top, x1, top + width, colour);
		}

		// A hollow ellipse around (x, y) with radii rx and ry: a ring of the given thickness (or a filled ellipse if
		// the ring would leave no hole).
		void ellipseRing(Rml::Mesh& mesh, float x, float y, float rx, float ry, float thickness, Colour colour)
		{
			const float innerX = rx - thickness;
			const float innerY = ry - thickness;
			if (innerX < 0.5F || innerY < 0.5F)
			{
				ellipse(mesh, x, y, rx, ry, colour);
				return;
			}
			constexpr int segments = 12;
			const auto base = static_cast<int>(mesh.vertices.size());
			for (int i = 0; i < segments; ++i)
			{
				const double angle = (2.0 * 3.14159265358979323846 * i) / segments;
				const double next = (2.0 * 3.14159265358979323846 * (i + 1)) / segments;
				const double c0 = std::cos(angle);
				const double s0 = std::sin(angle);
				const double c1 = std::cos(next);
				const double s1 = std::sin(next);
				mesh.vertices.push_back(
					{{static_cast<float>(x + (rx * c0)), static_cast<float>(y + (ry * s0))}, colour, {}});
				mesh.vertices.push_back(
					{{static_cast<float>(x + (rx * c1)), static_cast<float>(y + (ry * s1))}, colour, {}});
				mesh.vertices.push_back(
					{{static_cast<float>(x + (innerX * c1)), static_cast<float>(y + (innerY * s1))}, colour, {}});
				mesh.vertices.push_back(
					{{static_cast<float>(x + (innerX * c0)), static_cast<float>(y + (innerY * s0))}, colour, {}});
				const int first = base + (i * 4);
				mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
			}
		}

		void line(Rml::Mesh& mesh, Rml::Vector2<double> a, Rml::Vector2<double> b, Colour colour, double width);

		void polyline(Rml::Mesh& mesh, std::initializer_list<Rml::Vector2<double>> points, Colour colour, double width)
		{
			const auto* previous = points.begin();
			for (const auto* point = points.begin(); point != points.end(); ++point)
			{
				if (point != points.begin())
					line(mesh, *previous, *point, colour, width);
				previous = point;
			}
		}

		// A flag on a stem: at (x, y) off the stem's outer edge, hanging down for an up stem and up for a down stem.
		void flag(Rml::Mesh& mesh, float x, float y, float width, float height, bool up, Colour colour)
		{
			const auto base = static_cast<int>(mesh.vertices.size());
			const float direction = up ? 1.0F : -1.0F;
			mesh.vertices.push_back({{x, y}, colour, {}});
			mesh.vertices.push_back({{x + width, y + (direction * height * 0.35F)}, colour, {}});
			mesh.vertices.push_back({{x + (width * 0.5F), y + (direction * height)}, colour, {}});
			mesh.vertices.push_back({{x, y + (direction * height)}, colour, {}});
			mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
		}

		// A key signature's alteration for each letter, C to B: sharps positive, flats negative, and beyond 7 for
		// theoretical sharp or flat keys.
		std::array<int, 7> keyAlterations(int signature)
		{
			std::array<int, 7> alterations{};
			constexpr std::array<int, 7> sharpOrder = {3, 0, 4, 1, 5, 2, 6}; // F C G D A E B
			constexpr std::array<int, 7> flatOrder = {6, 2, 5, 1, 4, 0, 3};  // B E A D G C F
			const int clamped = std::clamp(signature, -14, 14);
			if (clamped > 0)
				for (int i = 0; i < clamped; ++i)
					++alterations.at(sharpOrder.at(static_cast<size_t>(i % 7)));
			else
				for (int i = 0; i < -clamped; ++i)
					--alterations.at(flatOrder.at(static_cast<size_t>(i % 7)));
			return alterations;
		}

		struct Spelling
		{
			int step = 0;       // diatonic step, C-1 at 0
			int accidental = 0; // -2 to 2
		};

		// A pitch's spelling in a major key: its diatonic step and accidental. Diatonic notes follow the key;
		// chromatic ones take the spelling with fewer accidentals, or in a tie the key's direction (sharps in sharp
		// keys, flats in flat keys).
		Spelling spellPitch(int pitch, int signature)
		{
			constexpr std::array<int, 7> naturalPitchClass = {0, 2, 4, 5, 7, 9, 11}; // C D E F G A B
			constexpr std::array<int, 12> letterSteps = {0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6};
			const int clamped = std::clamp(pitch, 0, 127);
			const int pitchClass = clamped % 12;
			const std::array<int, 7> alterations = keyAlterations(signature);
			const auto stepOf = [&](int letter, int accidental)
			{
				const int octave = (clamped - naturalPitchClass.at(static_cast<size_t>(letter)) - accidental) / 12;
				return (octave * 7) + letter;
			};
			for (int letter = 0; letter < 7; ++letter)
			{
				const int altered = (((naturalPitchClass.at(static_cast<size_t>(letter)) +
										  alterations.at(static_cast<size_t>(letter))) %
										 12) +
										12) %
					12;
				if (altered == pitchClass)
					return {stepOf(letter, alterations.at(static_cast<size_t>(letter))),
						alterations.at(static_cast<size_t>(letter))};
			}
			Spelling raised;
			Spelling lowered;
			bool hasRaised = false;
			bool hasLowered = false;
			for (int letter = 0; letter < 7; ++letter)
			{
				const int altered =
					naturalPitchClass.at(static_cast<size_t>(letter)) + alterations.at(static_cast<size_t>(letter));
				if ((((altered + 1) % 12) + 12) % 12 == pitchClass)
				{
					raised = {stepOf(letter, alterations.at(static_cast<size_t>(letter)) + 1),
						alterations.at(static_cast<size_t>(letter)) + 1};
					hasRaised = true;
				}
				if ((((altered - 1) % 12) + 12) % 12 == pitchClass)
				{
					lowered = {stepOf(letter, alterations.at(static_cast<size_t>(letter)) - 1),
						alterations.at(static_cast<size_t>(letter)) - 1};
					hasLowered = true;
				}
			}
			if (hasRaised && hasLowered)
			{
				const int raisedCount = std::abs(raised.accidental);
				const int loweredCount = std::abs(lowered.accidental);
				if (raisedCount != loweredCount)
					return raisedCount < loweredCount ? raised : lowered;
				return signature >= 0 ? raised : lowered;
			}
			if (hasRaised)
				return raised;
			if (hasLowered)
				return lowered;
			return {((clamped / 12) * 7) + letterSteps.at(static_cast<size_t>(clamped % 12)), 0};
		}

		// A note's value as a power of two of quarter notes: whole 2, half 1, quarter 0, eighth -1, down to -4.
		int noteValueExponent(int64_t lengthTicks)
		{
			if (lengthTicks <= 0)
				return 0;
			const double quarters = static_cast<double>(lengthTicks) / static_cast<double>(time::g_ticksPerQuarter);
			return std::clamp(static_cast<int>(std::lround(std::log2(quarters))), -4, 2);
		}

		enum class Clef : uint8_t
		{
			Treble,
			Bass,
			Percussion,
		};

		int clefCenterStep(Clef clef)
		{
			return clef == Clef::Bass ? 29 : 41; // the middle line: D3 for bass, B4 for treble and percussion
		}

		// The clef whose staff holds a part's range with the fewest ledger steps, treble on a tie.
		Clef chooseClef(int lowestStep, int highestStep)
		{
			const auto outside = [lowestStep, highestStep](int center)
			{ return std::max(0, (center - 4) - lowestStep) + std::max(0, highestStep - (center + 4)); };
			return outside(clefCenterStep(Clef::Treble)) <= outside(clefCenterStep(Clef::Bass)) ? Clef::Treble
																								: Clef::Bass;
		}

		float accidentalWidth(float unit, int accidental)
		{
			const float symbols = static_cast<float>(std::max(1, std::abs(accidental)));
			const float single = std::max(3.0F, std::round(unit * 0.8F));
			const float gap = std::max(1.0F, std::round(unit * 0.2F));
			return (symbols * single) + ((symbols - 1.0F) * gap);
		}

		void sharpSign(Rml::Mesh& mesh, float left, float top, float width, float height, float stroke, Colour colour)
		{
			const float margin = std::max(0.0F, std::round((width - stroke) * 0.25F));
			const float first = left + margin;
			const float second = left + width - stroke - margin;
			quad(mesh, first, top, first + stroke, top + height, colour);
			quad(mesh, second, top, second + stroke, top + height, colour);
			const float cross = std::max(0.0F, std::round(height * 0.3F));
			quad(mesh, left, top + cross, left + width, (top + cross) + stroke, colour);
			quad(mesh, left, (top + height) - cross - stroke, left + width, (top + height) - cross, colour);
		}

		void flatSign(Rml::Mesh& mesh, float left, float top, float width, float height, float stroke, Colour colour)
		{
			quad(mesh, left, top, left + stroke, top + height, colour);
			const float rx = std::max(1.0F, std::round(width * 0.45F));
			const float ry = std::max(1.0F, std::round(height * 0.22F));
			ellipse(mesh, left + width - rx, (top + height) - ry, rx, ry, colour);
		}

		void drawAccidental(Rml::Mesh& mesh, int accidental, float left, float y, float unit, Colour colour)
		{
			if (accidental == 0)
				return;
			const int count = std::abs(accidental);
			const float halfHeight = std::max(2.0F, std::round(unit * 1.1F));
			const float top = std::round(y - halfHeight);
			const float height = 2.0F * halfHeight;
			const float stroke = std::max(1.0F, std::round(unit * 0.22F));
			const float single = std::max(3.0F, std::round(unit * 0.8F));
			const float gap = std::max(1.0F, std::round(unit * 0.2F));
			for (int i = 0; i < count; ++i)
			{
				const float symbolLeft = left + (static_cast<float>(i) * (single + gap));
				if (accidental > 0)
					sharpSign(mesh, symbolLeft, top, single, height, stroke, colour);
				else
					flatSign(mesh, symbolLeft, top, single, height, stroke, colour);
			}
		}

		void drawClef(Rml::Mesh& mesh, Clef clef, float x, float centerY, float unit, Colour colour)
		{
			const double stroke = std::max(1.0F, std::round(unit * 0.3F));
			const auto point = [&](double dx, double dy)
			{ return Rml::Vector2<double>{x + (dx * unit), centerY + (dy * unit)}; };
			if (clef == Clef::Percussion)
			{
				for (const float at : {-0.6F, 0.6F})
				{
					const float bar = std::round(x + (at * unit));
					quad(mesh, bar, centerY - (2.0F * unit), bar + std::max(1.0F, std::round(unit * 0.6F)),
						centerY + (2.0F * unit), colour);
				}
				return;
			}
			if (clef == Clef::Treble)
			{
				polyline(mesh, {point(0, -3.4), point(0, 4.2)}, colour, stroke);
				polyline(mesh,
					{point(0, -3.4), point(1.1, -2.4), point(1.4, -1.2), point(0.9, -0.1), point(-0.3, 0.4),
						point(-0.9, 1.4), point(-0.3, 2.3), point(0.8, 2.1), point(1.3, 1.1)},
					colour, stroke);
				polyline(mesh, {point(0, 2.6), point(-0.7, 3.6), point(-1.0, 4.2)}, colour, stroke);
				return;
			}
			ellipse(mesh, x, centerY - (2.0F * unit), unit * 0.8F, unit * 0.5F, colour);
			polyline(mesh, {point(0.5, -2.3), point(1.0, -1.0), point(0.7, 0.9), point(0.0, 2.3), point(-0.8, 3.0)},
				colour, stroke);
			ellipse(mesh, x + (1.1F * unit), centerY - (3.0F * unit), unit * 0.22F, unit * 0.22F, colour);
			ellipse(mesh, x + (1.1F * unit), centerY - (1.0F * unit), unit * 0.22F, unit * 0.22F, colour);
		}

		// A line of the given width from a to b, with square ends, so that lines meeting at an angle leave no gap.
		void line(Rml::Mesh& mesh, Rml::Vector2<double> a, Rml::Vector2<double> b, Colour colour, double width)
		{
			const double length = std::hypot(b.x - a.x, b.y - a.y);
			if (length < 1e-9)
				return;
			const double half = width / 2.0;
			const double dx = (b.x - a.x) / length * half;
			const double dy = (b.y - a.y) / length * half;
			const auto vertex = [](double x, double y)
			{ return Rml::Vector2f(static_cast<float>(x), static_cast<float>(y)); };
			const auto base = static_cast<int>(mesh.vertices.size());
			mesh.vertices.push_back({vertex(a.x - dx - dy, a.y - dy + dx), colour, {}});
			mesh.vertices.push_back({vertex(b.x + dx - dy, b.y + dy + dx), colour, {}});
			mesh.vertices.push_back({vertex(b.x + dx + dy, b.y + dy - dx), colour, {}});
			mesh.vertices.push_back({vertex(a.x - dx + dy, a.y - dy - dx), colour, {}});
			mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
		}

		// A drum sound's notehead around (x, y), rx and ry to either side; long ones (half and whole notes) are hollow,
		// or ringed where the head has no inside.
		void drawNotehead(Rml::Mesh& mesh, PartContents::Notehead head, bool isLong, float x, float y, float rx,
			float ry, Colour colour)
		{
			using Notehead = PartContents::Notehead;
			const float stroke = std::max(1.0F, std::round(std::min(rx, ry) * 0.35F));
			const auto point = [&](double dx, double dy) { return Rml::Vector2<double>{x + (dx * rx), y + (dy * ry)}; };
			// A shape filled, or its outline for a long note.
			const auto shape = [&](std::initializer_list<Rml::Vector2<double>> corners)
			{
				if (isLong)
				{
					polyline(mesh, corners, colour, stroke);
					line(mesh, *(corners.end() - 1), *corners.begin(), colour, stroke);
					return;
				}
				const auto base = static_cast<int>(mesh.vertices.size());
				for (const Rml::Vector2<double>& corner : corners)
					mesh.vertices.push_back(
						{Rml::Vector2f(static_cast<float>(corner.x), static_cast<float>(corner.y)), colour, {}});
				for (int i = 1; i + 1 < static_cast<int>(corners.size()); ++i)
					mesh.indices.insert(mesh.indices.end(), {base, base + i, base + i + 1});
			};
			const auto cross = [&](double size)
			{
				line(mesh, point(-size, -size), point(size, size), colour, stroke);
				line(mesh, point(-size, size), point(size, -size), colour, stroke);
			};
			switch (head)
			{
			case Notehead::Default:
				if (isLong)
					ellipseRing(mesh, x, y, rx, ry, std::max(1.0F, std::round(std::min(rx, ry) * 0.45F)), colour);
				else
					ellipse(mesh, x, y, rx, ry, colour);
				break;
			case Notehead::Circled:
				ellipseRing(mesh, x, y, rx, ry, stroke, colour);
				if (!isLong)
					ellipse(mesh, x, y, rx * 0.5F, ry * 0.5F, colour);
				break;
			case Notehead::X:
			case Notehead::CircleX:
				if (isLong || head == Notehead::CircleX)
				{
					ellipseRing(mesh, x, y, rx, ry, stroke, colour);
					cross(0.6);
				}
				else
				{
					cross(1.0);
				}
				break;
			case Notehead::Plus:
				if (isLong)
					ellipseRing(mesh, x, y, rx, ry, stroke, colour);
				line(mesh, point(-1, 0), point(1, 0), colour, stroke);
				line(mesh, point(0, -1), point(0, 1), colour, stroke);
				break;
			case Notehead::Diamond:
				shape({point(0, -1), point(1, 0), point(0, 1), point(-1, 0)});
				break;
			case Notehead::TriangleUp:
				shape({point(0, -1), point(1, 1), point(-1, 1)});
				break;
			case Notehead::TriangleDown:
				shape({point(-1, -1), point(1, -1), point(0, 1)});
				break;
			case Notehead::TriangleLeft:
				shape({point(1, -1), point(1, 1), point(-1, 0)});
				break;
			case Notehead::TriangleRight:
				shape({point(-1, -1), point(1, 0), point(-1, 1)});
				break;
			case Notehead::Slash:
				shape({point(0.3, -1), point(1, -1), point(-0.3, 1), point(-1, 1)});
				break;
			case Notehead::Rectangular:
				shape({point(-1, -1), point(1, -1), point(1, 1), point(-1, 1)});
				break;
			}
		}

		// The mark of a drum sound's playing technique around (x, y), radius to either side.
		void drawTechnique(
			Rml::Mesh& mesh, PartContents::TechniqueMark mark, float x, float y, float radius, Colour colour)
		{
			const float stroke = std::max(1.0F, std::round(radius * 0.35F));
			if (mark == PartContents::TechniqueMark::Open || mark == PartContents::TechniqueMark::HalfOpen)
				ellipseRing(mesh, x, y, radius, radius, stroke, colour);
			if (mark == PartContents::TechniqueMark::Closed)
				line(mesh, {x - radius, y}, {x + radius, y}, colour, stroke);
			if (mark == PartContents::TechniqueMark::Closed || mark == PartContents::TechniqueMark::HalfOpen)
				line(mesh, {x, y - radius}, {x, y + radius}, colour, stroke);
		}

		// Where notation has a part's note: by its pitch in the part's key, or at its drum sound's display note, whose
		// accidental a percussion staff doesn't show. None for a drum sound without an instrument type.
		std::optional<Spelling> notated(const PartContents::Part& part, const PartContents::Note& note)
		{
			const PartContents::DrumNotation* drum = part.drum(note);
			if (drum == nullptr)
				return spellPitch(note.pitch, part.keySignature);
			if (!drum->shown)
				return std::nullopt;
			return Spelling{spellPitch(drum->displayNote, 0).step, 0};
		}

		// A number attribute; fallback if it is missing or not a finite number.
		double number(Rml::Element& element, const char* name, double fallback)
		{
			const auto value = element.GetAttribute<double>(name, fallback);
			return std::isfinite(value) ? value : fallback;
		}

		// A premultiplied colour scaled by a factor from 0 to 1, as if drawn that much more transparent.
		Colour scaled(Colour colour, double factor)
		{
			const auto part = [factor](uint8_t value)
			{ return static_cast<uint8_t>(std::lround(static_cast<double>(value) * factor)); };
			return {part(colour.red), part(colour.green), part(colour.blue), part(colour.alpha)};
		}

		// The lanes in a frame of lanes with these tops (dp, each lane's and the bottom of the last): the first whose
		// bottom is below the frame's top, and the one after the last whose top is above its bottom.
		std::pair<size_t, size_t> lanesIn(const std::vector<double>& tops, double top, double bottom, float dpRatio)
		{
			if (tops.size() < 2)
				return {0, 0};
			const auto first =
				static_cast<size_t>(std::upper_bound(tops.begin() + 1, tops.end(), top / dpRatio) - (tops.begin() + 1));
			size_t last = first;
			while (last + 1 < tops.size() && tops[last] * dpRatio < bottom)
				++last;
			return {first, last};
		}

		// The longest of the lengths, 0 for none.
		template <typename Items> double longestOf(const Items& items)
		{
			double longest = 0.0;
			for (const auto& item : items)
				longest = std::max(longest, item.length);
			return longest;
		}

		// The end of the text's first characters that fit in width pixels: 0 if none does. Cuts between UTF-8
		// characters only.
		size_t fitting(Rml::FontEngineInterface& fonts, Rml::FontFaceHandle font, const std::string& text,
			const Rml::TextShapingContext& shaping, float width)
		{
			if (static_cast<float>(fonts.GetStringWidth(font, text, shaping)) <= width)
				return text.size();
			std::vector<size_t> ends; // after each character
			for (size_t i = 1; i <= text.size(); ++i)
				if (i == text.size() || (static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U)
					ends.push_back(i);
			// The longest prefix that fits, by binary search over the characters' ends.
			size_t fits = 0;
			size_t low = 0;
			size_t high = ends.size();
			while (low < high)
			{
				const size_t middle = (low + high) / 2;
				if (static_cast<float>(fonts.GetStringWidth(font, text.substr(0, ends[middle]), shaping)) <= width)
				{
					fits = ends[middle];
					low = middle + 1;
				}
				else
				{
					high = middle;
				}
			}
			return fits;
		}
	}

	Colour brightened(Colour colour, double brightness)
	{
		const double level = std::isfinite(brightness) ? std::clamp(brightness, 0.0, 1.0) : 0.5;
		if (level <= 0.5)
			return scaled(colour, level / 0.5);
		// Toward white at the colour's own alpha: premultiplied, white is the alpha in every channel.
		const double toward = (level - 0.5) / 0.5;
		const auto part = [&colour, toward](uint8_t value)
		{
			return static_cast<uint8_t>(std::lround(static_cast<double>(value) +
				((static_cast<double>(colour.alpha) - static_cast<double>(value)) * toward)));
		};
		return {part(colour.red), part(colour.green), part(colour.blue), colour.alpha};
	}

	void registerCanvas(RmlUi& rmlui)
	{
		Rml::StyleSheetSpecification::RegisterProperty("stroke-color", "transparent", false).AddParser("color");
		Rml::StyleSheetSpecification::RegisterProperty("stroke-width", "1px", false).AddParser("length");
		Rml::StyleSheetSpecification::RegisterProperty("own-fill-opacity", "1", false).AddParser("number");
		Rml::StyleSheetSpecification::RegisterProperty("own-color-tint", "none", false)
			.AddParser("keyword", "none")
			.AddParser("color");
		Rml::StyleSheetSpecification::RegisterProperty("event-inset", "0px", false).AddParser("length");
		Rml::StyleSheetSpecification::RegisterProperty("event-radius", "0px", false).AddParser("length");
		Rml::StyleSheetSpecification::RegisterProperty("handle-size", "6dp", false).AddParser("length");
		rmlui.registerElement<EventLanes>("event-lanes");
		rmlui.registerElement<EventNames>("event-names");
		rmlui.registerElement<PartContents>("part-contents");
		rmlui.registerElement<Waveform>("waveform");
		rmlui.registerElement<Curve>("curve");
		rmlui.registerElement<FadeLines>("fade-lines");
		rmlui.registerElement<Ruler>("ruler");
	}

	uint32_t spanColor(const std::string& text)
	{
		if (!engine::isColor(text))
			return 0;
		return (static_cast<uint32_t>(std::stoul(text.substr(1), nullptr, 16)) << 8U) | 0xffU;
	}

	int keySignatureForRoot(const std::string& rootKey)
	{
		const std::optional<int> tonic = engine::rootKeyFromName(rootKey);
		if (!tonic || *tonic < 0)
			return 0;
		constexpr std::array<int, 12> signatures = {0, -5, 2, -3, 4, -1, 6, 1, -4, 3, -2, 5};
		return signatures.at(static_cast<size_t>(*tonic));
	}

	float Canvas::Frame::x(double position) const
	{
		return static_cast<float>(std::round(position / unitsPerPixel) - left);
	}

	void Canvas::changed()
	{
		m_dirty = true;
		if (Rml::Context* context = GetContext())
			context->RequestNextUpdate(0);
	}

	Colour Canvas::fill()
	{
		const Rml::ComputedValues& values = GetComputedValues();
		return values.color().ToPremultiplied(values.opacity());
	}

	Colour Canvas::stroke()
	{
		const Rml::Property* colour = GetProperty("stroke-color");
		return colour == nullptr ? Colour()
								 : colour->Get<Rml::Colourb>().ToPremultiplied(GetComputedValues().opacity());
	}

	Canvas::OwnColors Canvas::ownColors()
	{
		OwnColors own;
		if (const Rml::Property* property = GetProperty("own-fill-opacity"))
		{
			const auto opacity = property->Get<float>();
			own.fillOpacity = std::isfinite(opacity) ? std::clamp(opacity, 0.0F, 1.0F) : 1.0F;
		}
		const Rml::Property* tint = GetProperty("own-color-tint");
		if (tint != nullptr && tint->unit == Rml::Unit::COLOUR)
			own.tint = tint->Get<Rml::Colourb>();
		own.opacity = GetComputedValues().opacity();
		return own;
	}

	Colour Canvas::OwnColors::fill(uint32_t rgba) const
	{
		const auto alpha = static_cast<uint8_t>(std::lround(static_cast<float>(rgba & 0xffU) * fillOpacity));
		return Rml::Colourb(static_cast<uint8_t>(rgba >> 24U), static_cast<uint8_t>(rgba >> 16U),
			static_cast<uint8_t>(rgba >> 8U), alpha)
			.ToPremultiplied(opacity);
	}

	std::optional<Colour> Canvas::OwnColors::line(uint32_t rgba) const
	{
		if (!tint)
			return std::nullopt;
		// The tint laid over the own color by the tint's alpha.
		const Rml::Colourb with = *tint;
		const auto over = [&with](uint32_t own, uint8_t to)
		{
			return static_cast<uint8_t>(std::lround(static_cast<float>(own) +
				((static_cast<float>(to) - static_cast<float>(own)) * static_cast<float>(with.alpha) / 255.0F)));
		};
		return Rml::Colourb(over((rgba >> 24U) & 0xffU, with.red), over((rgba >> 16U) & 0xffU, with.green),
			over((rgba >> 8U) & 0xffU, with.blue), static_cast<uint8_t>(rgba & 0xffU))
			.ToPremultiplied(opacity);
	}

	float Canvas::eventInset()
	{
		const Rml::Property* inset = GetProperty("event-inset");
		const float pixels = inset == nullptr ? 0.0F : ResolveLength(inset->GetNumericValue());
		return pixels > 0.0F ? std::round(pixels) : 0.0F;
	}

	float Canvas::eventRadius()
	{
		const Rml::Property* radius = GetProperty("event-radius");
		return radius == nullptr ? 0.0F : std::max(ResolveLength(radius->GetNumericValue()), 0.0F);
	}

	float Canvas::strokeWidth()
	{
		const Rml::Property* width = GetProperty("stroke-width");
		const float pixels = width == nullptr ? 0.0F : ResolveLength(width->GetNumericValue());
		return pixels > 0.0F ? std::max(1.0F, std::round(pixels)) : 0.0F; // whole pixels stay sharp
	}

	void Canvas::OnRender()
	{
		const Rml::Context* context = GetContext();
		if (context == nullptr)
			return;
		const float dpRatio = context->GetDensityIndependentPixelRatio();
		const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Content);
		const double unitsPerPixel = m_end > m_start && size.x > 0.0F ? (m_end - m_start) / size.x : m_scale / dpRatio;
		const double left = std::round(m_start / unitsPerPixel);
		const double top = std::round(m_scrollTop * dpRatio);
		const bool inView = left >= m_built.left && left + size.x <= m_built.right && top >= m_built.top &&
			top + size.y <= m_built.bottom;
		if (m_dirty || !inView || unitsPerPixel != m_built.unitsPerPixel || size != m_built.size ||
			dpRatio != m_built.dpRatio)
		{
			m_built = Frame{
				unitsPerPixel, left - size.x, top - size.y, left + (2.0 * size.x), top + (2.0 * size.y), size, dpRatio};
			Rml::TexturedMeshList meshes;
			build(m_built, meshes);
			m_pieces.clear();
			for (Rml::TexturedMesh& mesh : meshes)
				if (!mesh.mesh.indices.empty())
					m_pieces.push_back({GetRenderManager()->MakeGeometry(std::move(mesh.mesh)), mesh.texture});
			m_dirty = false;
			++m_builds;
		}
		if (m_pieces.empty())
			return;

		Rml::RenderManager& render = *GetRenderManager();
		const Rml::Vector2f corner = GetAbsoluteOffset(Rml::BoxArea::Content).Round();
		const Rml::Rectanglei box =
			Rml::Rectanglei::FromPositionSize({static_cast<int>(corner.x), static_cast<int>(corner.y)},
				{static_cast<int>(std::round(size.x)), static_cast<int>(std::round(size.y))});
		const Rml::Rectanglei outer = render.GetScissorRegion();
		const Rml::Rectanglei clip = outer.Valid() ? box.Intersect(outer) : box;
		if (!clip.Valid())
			return; // outside its ancestors' clipping
		render.SetScissorRegion(clip);
		const Rml::Vector2f translation =
			corner + Rml::Vector2f(static_cast<float>(m_built.left - left), static_cast<float>(m_built.top - top));
		for (const Piece& piece : m_pieces)
			piece.geometry.Render(translation, piece.texture);
		render.SetScissorRegion(outer);
	}

	void Canvas::OnAttributeChange(const Rml::ElementAttributes& changed)
	{
		Rml::Element::OnAttributeChange(changed);
		if (drawsWith(changed))
			this->changed();
		if (changed.find("start") == changed.end() && changed.find("scale") == changed.end() &&
			changed.find("end") == changed.end() && changed.find("scroll-top") == changed.end())
			return;
		m_start = number(*this, "start", 0.0);
		m_end = number(*this, "end", m_start); // also for a start before 0
		const double scale = number(*this, "scale", 1.0);
		m_scale = scale > 0.0 ? scale : 1.0;
		m_scrollTop = number(*this, "scroll-top", 0.0);
		if (Rml::Context* context = GetContext())
			context->RequestNextUpdate(0);
	}

	void Canvas::OnPropertyChange(const Rml::PropertyIdSet& changed)
	{
		Rml::Element::OnPropertyChange(changed);
		m_dirty = true; // colors, widths or fonts
	}

	void Canvas::followFont()
	{
		// RmlUi gives fonts a new version when their glyphs must be generated again, e.g. after RmlUi released them.
		const Rml::FontFaceHandle font = GetFontFaceHandle();
		const int version = font == 0 ? -1 : Rml::GetFontEngineInterface()->GetVersion(font);
		if (version != m_fontVersion)
		{
			m_fontVersion = version;
			changed();
		}
	}

	void EventLanes::setLanes(std::vector<Lane> lanes)
	{
		m_lanes = std::move(lanes);
		m_tops.assign(1, 0.0);
		m_longest.clear();
		for (const Lane& lane : m_lanes)
		{
			m_tops.push_back(m_tops.back() + lane.height);
			double longest = 0.0;
			for (const TimeSpan& event : lane.events)
				longest = std::max(longest, event.length);
			m_longest.push_back(longest);
		}
		changed();
	}

	void EventLanes::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		if (m_lanes.empty())
			return;
		const double bodyOpacity = std::clamp(number(*this, "body-opacity", 1.0), 0.0, 1.0);
		const Colour body = scaled(fill(), bodyOpacity);
		const Colour outline = stroke();
		// Read once per build, not per event.
		const OwnColors own = ownColors();
		const float stroked = strokeWidth();
		const float width = outline.alpha == 0 ? 0.0F : stroked;
		// An own-color-tint outlines events with a color in stroke-width, also without a stroke-color.
		const float tinted = own.tint ? stroked : width;
		const float inset = eventInset();
		const float radius = eventRadius();
		// Events reaching beyond the frame end just outside it, so their outline there stays out of view, whichever
		// width it has: the tinted one is never narrower.
		const float first = -(tinted + radius + 1.0F);
		const float last = static_cast<float>(frame.right - frame.left) + tinted + radius + 1.0F;
		const double from = frame.from();
		const double to = frame.to();
		Rml::Mesh mesh;
		// The first lane whose bottom is below the frame's top.
		auto lane = static_cast<size_t>(
			std::upper_bound(m_tops.begin() + 1, m_tops.end(), frame.top / frame.dpRatio) - (m_tops.begin() + 1));
		for (; lane < m_lanes.size() && m_tops[lane] * frame.dpRatio < frame.bottom; ++lane)
		{
			float y0 = frame.y(std::round(m_tops[lane] * frame.dpRatio));
			float y1 = frame.y(std::round(m_tops[lane + 1] * frame.dpRatio));
			if (y1 <= y0)
				continue;
			// Off the lane's edges, if it is high enough to keep a pixel between them.
			if (y1 - y0 > 2.0F * inset)
			{
				y0 += inset;
				y1 -= inset;
			}
			// By start, none longer than the longest: the first event reaching into the frame starts at most that
			// much before it.
			const std::vector<TimeSpan>& events = m_lanes[lane].events;
			auto event = std::lower_bound(events.begin(), events.end(), from - m_longest[lane],
				[](const TimeSpan& span, double position) { return span.start < position; });
			for (; event != events.end() && event->start < to; ++event)
			{
				if (event->end() <= from)
					continue;
				const float x0 = std::max(frame.x(event->start), first);
				const float x1 = std::max(std::min(frame.x(event->end()), last), x0 + 1.0F);
				if (event->color == 0)
				{
					rounded(mesh, x0, y0, x1, y1, body, outline, width, radius);
					continue;
				}
				const std::optional<Colour> line = own.line(event->color);
				rounded(mesh, x0, y0, x1, y1, scaled(own.fill(event->color), bodyOpacity), line ? *line : outline,
					line ? tinted : width, radius);
			}
		}
		meshes.push_back({std::move(mesh), {}});
	}

	bool EventLanes::drawsWith(const Rml::ElementAttributes& changed) const
	{
		return changed.count("body-opacity") != 0;
	}

	void EventNames::setLanes(std::vector<Lane> lanes)
	{
		m_lanes = std::move(lanes);
		m_tops.assign(1, 0.0);
		m_longest.clear();
		for (const Lane& lane : m_lanes)
		{
			m_tops.push_back(m_tops.back() + lane.height);
			m_longest.push_back(longestOf(lane.names));
		}
		changed();
	}

	bool EventNames::drawsWith(const Rml::ElementAttributes& changed) const
	{
		return changed.count("hide-truncated") != 0;
	}

	void EventNames::OnRender()
	{
		followFont();
		Canvas::OnRender();
	}

	void EventNames::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		const Rml::FontFaceHandle font = GetFontFaceHandle();
		if (m_lanes.empty() || font == 0)
			return;
		Rml::FontEngineInterface& fonts = *Rml::GetFontEngineInterface();
		const Rml::ComputedValues& computed = GetComputedValues();
		const Rml::TextShapingContext shaping{
			computed.language(), computed.direction(), computed.font_kerning(), computed.letter_spacing()};
		const Colour text = fill();
		const float inset = eventInset();
		const float margin = std::round(computed.font_size() / 4.0F);
		const Rml::FontMetrics& metrics = fonts.GetFontMetrics(font);
		const float lineHeight = std::ceil(metrics.ascent + metrics.descent);
		const bool hideTruncated = HasAttribute("hide-truncated");
		const Colour plate = stroke();
		const float radius = eventRadius();
		const double from = frame.from();
		const double to = frame.to();
		Rml::Mesh plates;
		Rml::TexturedMeshList glyphs;
		const auto [firstLane, endLane] = lanesIn(m_tops, frame.top, frame.bottom, frame.dpRatio);
		for (size_t lane = firstLane; lane < endLane; ++lane)
		{
			const float top = frame.y(std::round(m_tops[lane] * frame.dpRatio));
			const float bottom = frame.y(std::round(m_tops[lane + 1] * frame.dpRatio));
			// Off the lane's top as events are, if it is high enough for the line then.
			const float y = bottom - top - (2.0F * inset) >= lineHeight ? top + inset : top;
			if (bottom - y < lineHeight)
				continue; // no room for a line of text
			const std::vector<Name>& names = m_lanes[lane].names;
			auto name = std::lower_bound(names.begin(), names.end(), from - m_longest[lane],
				[](const Name& item, double position) { return item.start < position; });
			for (; name != names.end() && name->start < to; ++name)
			{
				if (name->end() <= from || name->text.empty())
					continue;
				const float x0 = frame.x(name->start) + margin;
				const float room = frame.x(name->end()) - margin - x0;
				if (room <= 0.0F)
					continue;
				const size_t fits = fitting(fonts, font, name->text, shaping, room);
				if (fits == 0 || (hideTruncated && fits < name->text.size()))
					continue;
				const int width = fonts.GenerateString(*GetRenderManager(), font, 0, name->text.substr(0, fits),
					{x0, y + std::round(static_cast<float>(metrics.ascent))}, text, computed.opacity(), shaping,
					glyphs);
				if (plate.alpha != 0)
					rounded(plates, x0 - margin, y, x0 + std::min(static_cast<float>(width) + margin, room + margin),
						y + lineHeight, plate, {}, 0.0F, radius);
			}
		}
		meshes.push_back({std::move(plates), {}});
		std::move(glyphs.begin(), glyphs.end(), std::back_inserter(meshes));
	}

	void PartContents::setLanes(std::vector<Lane> lanes)
	{
		m_lanes = std::move(lanes);
		m_tops.assign(1, 0.0);
		m_longest.clear();
		m_ranges.clear();
		for (const Lane& lane : m_lanes)
		{
			m_tops.push_back(m_tops.back() + lane.height);
			m_longest.push_back(longestOf(lane.parts));
			std::vector<Range>& ranges = m_ranges.emplace_back();
			for (const Part& part : lane.parts)
			{
				Range range;
				range.lowest = 127;
				range.highest = 0;
				range.longest = longestOf(part.notes);
				bool spelled = false;
				for (const Note& note : part.notes)
				{
					range.lowest = std::min(range.lowest, part.row(note));
					range.highest = std::max(range.highest, part.row(note));
					if (const auto spelling = part.drums ? std::nullopt : notated(part, note))
					{
						// A drum sound's voice says where its stem goes: that has room too.
						constexpr int stem = 4;
						const DrumNotation* drum = part.drum(note);
						const int lowest = spelling->step - (drum != nullptr && drum->voice % 2 != 0 ? stem : 0);
						const int highest = spelling->step + (drum != nullptr && drum->voice % 2 == 0 ? stem : 0);
						range.lowestStep = spelled ? std::min(range.lowestStep, lowest) : lowest;
						range.highestStep = spelled ? std::max(range.highestStep, highest) : highest;
						spelled = true;
					}
				}
				ranges.push_back(range);
			}
		}
		changed();
	}

	bool PartContents::drawsWith(const Rml::ElementAttributes& changed) const
	{
		return changed.count("brightness") != 0 || changed.count("controller-brightness") != 0;
	}

	void PartContents::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		if (m_lanes.empty())
			return;
		const Colour notes = brightened(fill(), number(*this, "brightness", 0.5));
		const Colour bars = brightened(stroke(), number(*this, "controller-brightness", 0.5));
		const float barWidth = std::max(1.0F, strokeWidth());
		const float inset = eventInset();
		const double from = frame.from();
		const double to = frame.to();
		Rml::Mesh mesh;
		const auto [firstLane, endLane] = lanesIn(m_tops, frame.top, frame.bottom, frame.dpRatio);
		for (size_t lane = firstLane; lane < endLane; ++lane)
		{
			float y0 = frame.y(std::round(m_tops[lane] * frame.dpRatio));
			float y1 = frame.y(std::round(m_tops[lane + 1] * frame.dpRatio));
			if (y1 - y0 > 2.0F * inset)
			{
				y0 += inset;
				y1 -= inset;
			}
			const float height = y1 - y0;
			if (height < 1.0F)
				continue;
			const std::vector<Part>& parts = m_lanes[lane].parts;
			const auto start = std::lower_bound(parts.begin(), parts.end(), from - m_longest[lane],
				[](const Part& part, double position) { return part.start < position; });
			for (auto part = start; part != parts.end() && part->start < to; ++part)
			{
				if (part->end() <= from)
					continue;
				const Range& range = m_ranges[lane][static_cast<size_t>(part - parts.begin())];
				const double left = std::max(part->start, from);
				const double right = std::min(part->end(), to);
				if (part->scores && !part->drums)
				{
					const float partLeft = frame.x(part->start);
					const float partRight = frame.x(part->end());
					const float partWidth = partRight - partLeft;
					const Clef clef = part->percussion != nullptr ? Clef::Percussion
																  : chooseClef(range.lowestStep, range.highestStep);
					const int centerStep = clefCenterStep(clef);
					const int topStep = std::max(range.highestStep, centerStep + 4);
					const int bottomStep = std::min(range.lowestStep, centerStep - 4);
					const int maxOffset = std::max(topStep - centerStep, centerStep - bottomStep);
					// A diatonic step's height, in whole pixels: the staff and the notes' range fit the box.
					float unit = std::max(1.0F, std::floor(height / 10.0F));
					float halfHeight = std::max(1.0F, std::round(unit * 0.75F));
					float halfWidth = std::max(2.0F, std::round(unit * 1.1F));
					if (maxOffset > 0)
					{
						const float fit = ((height / 2.0F) - halfHeight) / static_cast<float>(maxOffset);
						unit = std::min(unit, std::max(1.0F, std::floor(fit)));
						halfHeight = std::max(1.0F, std::round(unit * 0.75F));
						halfWidth = std::max(2.0F, std::round(unit * 1.1F));
					}
					halfHeight = std::min(halfHeight, std::max(1.0F, std::floor(height / 2.0F)));
					const float centerY = std::round(y0 + (height / 2.0F));
					const Colour staff = stroke();
					const float staffX0 = frame.x(left);
					const float staffX1 = frame.x(right);
					if (staff.alpha != 0 && staffX1 > staffX0)
						for (int offset = -4; offset <= 4; offset += 2)
							horizontal(
								mesh, staffX0, staffX1, centerY - (static_cast<float>(offset) * unit), barWidth, staff);
					const float clefMargin = std::round(unit * 3.0F);
					const bool drawClefGlyph = staff.alpha != 0 && partWidth >= (clefMargin * 2.0F);
					if (drawClefGlyph)
						drawClef(mesh, clef, partLeft + std::round(clefMargin * 0.5F), centerY, unit, staff);
					const float noteHalfWidth = std::min(halfWidth, std::floor(partWidth / 2.0F));
					if (notes.alpha != 0 && noteHalfWidth >= 1.0F)
					{
						const float stemWidth = std::max(1.0F, std::round(unit * 0.25F));
						const float stemLength = 4.0F * unit;
						const float ledgerHalf = noteHalfWidth + std::max(1.0F, std::round(unit / 2.0F));
						struct ShownNote
						{
							const Note* note = nullptr;
							int exponent = 0;
							float cx = 0.0F;
							float cy = 0.0F;
						};
						// The notes by voice: a drum map's four, whose stems go up and down in turn, or all in one.
						std::array<std::vector<ShownNote>, 4> voices;
						auto note = std::lower_bound(part->notes.begin(), part->notes.end(), left,
							[](const Note& item, double position) { return item.start < position; });
						for (; note != part->notes.end() && note->start < right; ++note)
						{
							const std::optional<Spelling> place = notated(*part, *note);
							if (!place)
								continue;
							const Spelling spelling = *place;
							const DrumNotation* drum = part->drum(*note);
							const int offset = spelling.step - centerStep;
							const float accWidth =
								spelling.accidental != 0 ? accidentalWidth(unit, spelling.accidental) : 0.0F;
							const float accGap =
								spelling.accidental != 0 ? std::max(1.0F, std::round(unit * 0.35F)) : 0.0F;
							const float leftLimit = partLeft + (drawClefGlyph ? clefMargin : 0.0F);
							const float minX = leftLimit + noteHalfWidth + accWidth + accGap;
							const float maxX = partRight - noteHalfWidth;
							const float cx = minX <= maxX ? std::clamp(frame.x(note->start), minX, maxX)
														  : (partLeft + partRight) * 0.5F;
							const float cy = std::clamp(
								centerY - (static_cast<float>(offset) * unit), y0 + halfHeight, y1 - halfHeight);
							if (staff.alpha != 0)
							{
								const float ledgerX0 = std::max(partLeft, cx - ledgerHalf);
								const float ledgerX1 = std::min(partRight, cx + ledgerHalf);
								for (int at = 6; at <= offset; at += 2)
									horizontal(mesh, ledgerX0, ledgerX1, centerY - (static_cast<float>(at) * unit),
										barWidth, staff);
								for (int at = -6; at >= offset; at -= 2)
									horizontal(mesh, ledgerX0, ledgerX1, centerY - (static_cast<float>(at) * unit),
										barWidth, staff);
							}
							if (spelling.accidental != 0)
							{
								const float gap = std::max(1.0F, std::round(unit * 0.35F));
								const float accLeft = cx - noteHalfWidth - gap - accWidth;
								drawAccidental(mesh, spelling.accidental, accLeft, cy, unit, notes);
							}
							const int exponent = noteValueExponent(note->lengthTicks);
							drawNotehead(mesh, drum != nullptr ? drum->notehead : Notehead::Default, exponent >= 1, cx,
								cy, noteHalfWidth, halfHeight, notes);
							const size_t voice = drum != nullptr ? drum->voice : 0;
							if (drum != nullptr && drum->mark != TechniqueMark::None)
							{
								const float radius = std::max(1.0F, std::round(unit * 0.6F));
								const float away = halfHeight + radius + std::max(1.0F, std::round(unit * 0.3F));
								drawTechnique(mesh, drum->mark, cx,
									std::clamp(
										voice % 2 == 0 ? cy + away : cy - away, y0 + radius, std::max(y0, y1 - radius)),
									radius, notes);
							}
							voices.at(voice).push_back({&*note, exponent, cx, cy});
						}
						const int beats = std::max(1, part->beats);
						const int beatType = part->beatType > 0 ? part->beatType : 4;
						int64_t beatTicks = (time::g_ticksPerQuarter * 4) / std::max(1, beatType);
						if (beatTicks <= 0)
							beatTicks = time::g_ticksPerQuarter;
						if ((beatType == 8 || beatType == 16) && beats > 3 && beats % 3 == 0)
							beatTicks *= 3;
						const auto beatOf = [beatTicks](int64_t ticks)
						{ return ticks >= 0 ? ticks / beatTicks : -(((-ticks) + beatTicks - 1) / beatTicks); };
						const auto stemXFor = [&](const ShownNote& item, bool up)
						{ return up ? item.cx + noteHalfWidth - stemWidth : item.cx - noteHalfWidth; };
						const auto drawStem = [&](const ShownNote& item, bool up, float endY)
						{
							const float stemX = stemXFor(item, up);
							quad(mesh, stemX, up ? endY : item.cy, stemX + stemWidth, up ? item.cy : endY, notes);
						};
						const float flagWidth = std::max(2.0F, std::round(unit * 0.9F));
						const float flagHeight = std::max(3.0F, std::round(unit * 1.4F));
						const float flagStep = std::max(2.0F, std::round(unit * 0.8F));
						const float beamThickness = std::max(1.0F, std::round(unit * 0.5F));
						const float beamSpacing = beamThickness + std::max(1.0F, std::round(unit * 0.4F));
						for (size_t voice = 0; voice < voices.size(); ++voice)
						{
							// Of notes at the same position the longest first, so that a shorter one can share a beam
							// with what follows, such as a hi-hat's eighths over a snare drum.
							std::vector<ShownNote>& shown = voices.at(voice);
							std::stable_sort(shown.begin(), shown.end(),
								[](const ShownNote& a, const ShownNote& b)
								{
									return std::make_pair(a.note->ticks, -a.exponent) <
										std::make_pair(b.note->ticks, -b.exponent);
								});
							// A drum map's voices have their stems' direction, other notes the side with more staff.
							const auto stemUp = [&](float y)
							{ return part->percussion != nullptr ? voice % 2 == 0 : y >= centerY; };
							size_t index = 0;
							while (index < shown.size())
							{
								const ShownNote& first = shown[index];
								if (first.exponent >= 0)
								{
									if (first.exponent <= 1)
									{
										const bool up = stemUp(first.cy);
										const float end = up ? std::max(y0, first.cy - stemLength)
															 : std::min(y1, first.cy + stemLength);
										if (up ? end < first.cy : end > first.cy)
											drawStem(first, up, end);
									}
									++index;
									continue;
								}
								size_t end = index + 1;
								while (end < shown.size() && shown[end].exponent == first.exponent &&
									shown[end].note->ticks > shown[end - 1].note->ticks &&
									beatOf(shown[end].note->ticks) == beatOf(first.note->ticks))
									++end;
								if (end - index >= 2)
								{
									float sum = 0.0F;
									for (size_t i = index; i < end; ++i)
										sum += shown[i].cy;
									const bool up = stemUp(sum / static_cast<float>(end - index));
									const int beams = -first.exponent;
									float minStemX = std::numeric_limits<float>::max();
									float maxStemX = std::numeric_limits<float>::lowest();
									float beamEdge =
										up ? std::numeric_limits<float>::max() : std::numeric_limits<float>::lowest();
									for (size_t i = index; i < end; ++i)
									{
										const float stemX = stemXFor(shown[i], up);
										minStemX = std::min(minStemX, stemX);
										maxStemX = std::max(maxStemX, stemX);
										const float desired = up ? shown[i].cy - stemLength : shown[i].cy + stemLength;
										beamEdge = up ? std::min(beamEdge, desired) : std::max(beamEdge, desired);
									}
									beamEdge = up ? std::max(y0, beamEdge) : std::min(y1, beamEdge);
									for (size_t i = index; i < end; ++i)
										if (up ? beamEdge < shown[i].cy : beamEdge > shown[i].cy)
											drawStem(shown[i], up, beamEdge);
									const float beamX0 = minStemX;
									const float beamX1 = maxStemX + stemWidth;
									for (int k = 0; k < beams; ++k)
									{
										if (up)
										{
											const float y = beamEdge + (static_cast<float>(k) * beamSpacing);
											quad(mesh, beamX0, y, beamX1, y + beamThickness, notes);
										}
										else
										{
											const float y =
												beamEdge - beamThickness - (static_cast<float>(k) * beamSpacing);
											quad(mesh, beamX0, y, beamX1, y + beamThickness, notes);
										}
									}
								}
								else
								{
									const bool up = stemUp(first.cy);
									const float stemEnd =
										up ? std::max(y0, first.cy - stemLength) : std::min(y1, first.cy + stemLength);
									if (up ? stemEnd < first.cy : stemEnd > first.cy)
									{
										drawStem(first, up, stemEnd);
										const int flags = -first.exponent;
										const float stemX = stemXFor(first, up);
										for (int k = 0; k < flags; ++k)
										{
											const float y = up ? stemEnd + (static_cast<float>(k) * flagStep)
															   : stemEnd - (static_cast<float>(k) * flagStep);
											flag(mesh, stemX + stemWidth, y, flagWidth, flagHeight, up, notes);
										}
									}
								}
								index = end;
							}
						}
					}
				}
				else if (notes.alpha != 0)
				{
					// Each pitch a row (part->row), the highest at the top: a line a row's share of the box high, at
					// most a sixth.
					const int pitches = range.highest - range.lowest + 1;
					const float line = std::max(
						1.0F, std::round(std::min(height / static_cast<float>(std::max(pitches, 1)), height / 6.0F)));
					const float step = pitches > 1 ? (height - line) / static_cast<float>(pitches - 1) : 0.0F;
					auto note = std::lower_bound(part->notes.begin(), part->notes.end(), left - range.longest,
						[](const Note& item, double position) { return item.start < position; });
					for (; note != part->notes.end() && note->start < right; ++note)
					{
						const double end = std::min(note->start + note->length, right);
						if (end <= left)
							continue;
						const float top = pitches > 1
							? std::round(y0 + (step * static_cast<float>(range.highest - part->row(*note))))
							: std::round(y0 + ((height - line) / 2.0F));
						if (part->drums)
						{
							// A line high, at least 4 dp, but inside the box and the part, its corners on whole pixels.
							const float partLeft = frame.x(part->start);
							const float partRight = frame.x(part->end());
							const float half = std::floor(std::min({std::max(line, std::round(4.0F * frame.dpRatio)),
															  height, partRight - partLeft}) /
								2.0F);
							if (half < 1.0F)
								continue;
							const float x = std::clamp(frame.x(note->start), partLeft + half, partRight - half);
							const float y = std::clamp(std::round(top + (line / 2.0F)), y0 + half, y1 - half);
							diamond(mesh, x, y, half, notes);
							continue;
						}
						const float x0 = frame.x(std::max(note->start, left));
						const float x1 = std::max(frame.x(end), x0 + 1.0F);
						quad(mesh, x0, top, x1, top + line, notes);
					}
				}
				if (bars.alpha == 0)
					continue;
				const auto controller = std::lower_bound(part->controllers.begin(), part->controllers.end(), left,
					[](const Controller& item, double position) { return item.position < position; });
				for (auto item = controller; item != part->controllers.end() && item->position < right; ++item)
				{
					// Inside the part: a bar at its end ends there too.
					const float x =
						std::max(frame.x(left), std::min(frame.x(item->position), frame.x(right) - barWidth));
					const float high = std::max(
						1.0F, std::round(static_cast<float>(std::clamp(item->value, 0.0, 1.0)) * height / 4.0F));
					quad(mesh, x, y1 - high, x + barWidth, y1, bars);
				}
			}
		}
		meshes.push_back({std::move(mesh), {}});
	}

	void Waveform::setPeaks(TimeSpan span, std::vector<PeakColumns> channels)
	{
		m_span = span;
		m_channels = std::move(channels);
		changed();
	}

	void Waveform::setColor(uint32_t color)
	{
		if (m_span.color == color)
			return;
		m_span.color = color;
		changed();
	}

	void Waveform::setVolume(VolumeLine volume)
	{
		const auto samePoints = [](const engine::GainPoint& a, const engine::GainPoint& b)
		{ return a.position == b.position && a.gain == b.gain && a.curve == b.curve; };
		if (volume.start == m_volume.start && volume.end == m_volume.end && volume.rate == m_volume.rate &&
			volume.offset == m_volume.offset && volume.gain == m_volume.gain &&
			std::equal(
				volume.points.begin(), volume.points.end(), m_volume.points.begin(), m_volume.points.end(), samePoints))
			return; // the display sends it on every move of a drag
		m_volume = std::move(volume);
		changed();
	}

	void Waveform::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		if (m_channels.empty() || !(m_span.length > 0.0))
			return;
		const std::optional<Colour> own = m_span.color == 0 ? std::nullopt : ownColors().line(m_span.color);
		const Colour colour = brightened(own ? *own : fill(), number(*this, "brightness", 0.5));
		if (colour.alpha == 0)
			return;
		// event-inset off the lane's edges, inside the padding, as <event-lanes> keeps events, unless that would leave
		// the waveform no pixel. That includes the lanes no higher than twice the inset, where events drop it, as the
		// content box is no higher than the lane.
		const float inset = eventInset();
		float area = frame.size.y;
		float offset = 0.0F;
		if (frame.size.y - (2.0F * inset) >= 1.0F)
		{
			offset = inset;
			area = frame.size.y - (2.0F * inset);
		}
		const float height = area / static_cast<float>(m_channels.size());
		const double gain = number(*this, "gain", 1.0);
		const double first = std::max(frame.left, std::round(m_span.start / frame.unitsPerPixel));
		const double last = std::min(frame.right, std::round(m_span.end() / frame.unitsPerPixel));
		Rml::Mesh mesh;
		for (size_t channel = 0; channel < m_channels.size(); ++channel)
		{
			const PeakColumns& peaks = m_channels[channel];
			const size_t columns = std::min(peaks.low.size(), peaks.high.size());
			if (columns == 0)
				continue;
			const double perColumn = m_span.length / static_cast<double>(columns);
			const double middle = frame.y(0.0) + offset + (height * (static_cast<float>(channel) + 0.5F));
			const double half = height / 2.0;
			double volume = 1.0; // at the pixel's middle
			const auto y = [&](int16_t sample)
			{
				return static_cast<float>(
					std::round(middle - (std::clamp(sample / 32767.0 * gain * volume, -1.0, 1.0) * half)));
			};
			float previousTop = 0.0F;
			float previousBottom = 0.0F;
			float previousEnd = -1.0F;
			for (auto i = static_cast<int64_t>(first); i < static_cast<int64_t>(last); ++i)
			{
				const auto pixel = static_cast<double>(i);
				// The columns the pixel covers: at least one.
				const double start = (pixel * frame.unitsPerPixel) - m_span.start;
				const double end = start + frame.unitsPerPixel;
				const auto a = static_cast<std::ptrdiff_t>(
					std::clamp(std::floor(start / perColumn), 0.0, static_cast<double>(columns - 1)));
				const auto b = static_cast<std::ptrdiff_t>(
					std::clamp(std::ceil(end / perColumn), static_cast<double>(a + 1), static_cast<double>(columns)));
				if (m_volume.rate > 0.0)
					volume = m_volume.gain *
						engine::curveGain(m_volume.points,
							static_cast<double>(m_volume.offset) +
								((((pixel + 0.5) * frame.unitsPerPixel) - m_volume.start) * m_volume.rate));
				const int16_t low = *std::min_element(peaks.low.begin() + a, peaks.low.begin() + b);
				const int16_t high = *std::max_element(peaks.high.begin() + a, peaks.high.begin() + b);
				const float top = y(high);
				const float bottom = std::max(y(low), top + 1.0F); // silence is a line
				const auto x = static_cast<float>(pixel - frame.left);
				if (top == previousTop && bottom == previousBottom && x == previousEnd)
				{
					// The same as the pixel before: widen its quad.
					mesh.vertices[mesh.vertices.size() - 3].position.x = x + 1.0F;
					mesh.vertices[mesh.vertices.size() - 2].position.x = x + 1.0F;
				}
				else
				{
					quad(mesh, x, top, x + 1.0F, bottom, colour);
				}
				previousTop = top;
				previousBottom = bottom;
				previousEnd = x + 1.0F;
			}
		}
		meshes.push_back({std::move(mesh), {}});
	}

	bool Waveform::drawsWith(const Rml::ElementAttributes& changed) const
	{
		return changed.count("brightness") != 0 || changed.count("gain") != 0;
	}

	void Curve::setPoints(std::vector<CurvePoint> points, bool handles, bool dashed)
	{
		m_points = std::move(points);
		m_handles = handles;
		m_dashed = dashed;
		changed();
	}

	void Curve::setVirginTerritory(bool on)
	{
		if (std::exchange(m_virginTerritory, on) != on)
			changed();
	}

	void Curve::setLevelBefore(std::optional<double> value)
	{
		if (std::exchange(m_levelBefore, value) != value)
			changed();
	}

	void Curve::setBendHandle(std::optional<size_t> point)
	{
		if (std::exchange(m_bendHandle, point) != point)
			changed();
	}

	void Curve::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		const Colour colour = stroke();
		const float width = strokeWidth();
		if ((m_points.empty() && !m_levelBefore) || colour.alpha == 0 || width <= 0.0F)
			return;
		// The path in the frame's pixels: x from the left of the frame, y from its top. Values from 0 to 1 keep the
		// line inside the element.
		const double right = frame.right - frame.left;
		const auto x = [&](double position) { return std::round(position / frame.unitsPerPixel) - frame.left; };
		const auto y = [&](double value)
		{ return frame.y(((1.0 - std::clamp(value, 0.0, 1.0)) * (frame.size.y - width)) + (width / 2.0)); };
		// A gap lifts the pen: no line from the point before it to the one after it.
		const Rml::Vector2<double> gap{std::numeric_limits<double>::quiet_NaN(), 0.0};
		std::vector<Rml::Vector2<double>> path;
		auto point =
			static_cast<size_t>(std::lower_bound(m_points.begin(), m_points.end(), frame.from(),
									[](const CurvePoint& p, double position) { return p.position < position; }) -
				m_points.begin());
		if (point > 0)
		{
			--point;
		}
		else if (m_levelBefore)
		{
			path.emplace_back(-1.0, y(*m_levelBefore));
			path.emplace_back(m_points.empty() ? right + 1.0 : x(m_points.front().position), y(*m_levelBefore));
		}
		else if (!m_virginTerritory)
		{
			path.emplace_back(-1.0, y(m_points.front().value)); // level before the first point
		}
		for (; point < m_points.size(); ++point)
		{
			const CurvePoint& from = m_points[point];
			const double x0 = x(from.position);
			path.emplace_back(x0, y(from.value));
			if (x0 > right)
				break;
			if (point + 1 == m_points.size())
			{
				if (!from.terminator && !m_virginTerritory)
					path.emplace_back(right + 1.0, y(from.value)); // level after the last point
				break;
			}
			if (from.terminator)
			{
				path.push_back(gap);
				continue;
			}
			const CurvePoint& to = m_points[point + 1];
			const double x1 = x(to.position);
			if (from.shape == engine::AutomationShape::Step)
			{
				path.emplace_back(x1, y(from.value));
			}
			else if (from.shape == engine::AutomationShape::Curve && x1 > x0)
			{
				// A piece every 2 pixels.
				const double begin = std::max(x0, -2.0);
				const auto pieces = static_cast<int64_t>(std::ceil((std::min(x1, right + 2.0) - begin) / 2.0));
				for (int64_t i = 1; i < pieces; ++i)
				{
					const double pixel = begin + (2.0 * static_cast<double>(i));
					path.emplace_back(pixel,
						y(from.value +
							((to.value - from.value) * engine::automationBend((pixel - x0) / (x1 - x0), from.curve))));
				}
			}
		}

		// Segments cut to the frame, so that a point far away doesn't make huge vertices.
		Rml::Mesh mesh;
		const double low = -width - 1.0;
		const double high = right + width + 1.0;
		for (size_t i = 1; i < path.size(); ++i)
		{
			Rml::Vector2<double> a = path[i - 1];
			Rml::Vector2<double> b = path[i];
			if (std::isnan(a.x) || std::isnan(b.x) || (a.x < low && b.x < low) || (a.x > high && b.x > high))
				continue;
			const auto cut = [](Rml::Vector2<double>& p, const Rml::Vector2<double>& q, double edge)
			{
				p.y += (q.y - p.y) * (edge - p.x) / (q.x - p.x);
				p.x = edge;
			};
			if (a.x < low)
				cut(a, b, low);
			if (b.x > high)
				cut(b, a, high);
			if (!m_dashed)
			{
				line(mesh, a, b, colour, width);
				continue;
			}
			// Dashes of 4 dp with gaps as long, counted from timeline position 0 so that they stay put when scrolling.
			const double dash = std::round(4.0 * frame.dpRatio);
			const double length = std::hypot(b.x - a.x, b.y - a.y);
			const auto at = [&](double along)
			{
				return Rml::Vector2<double>{a.x + ((b.x - a.x) * along / length), a.y + ((b.y - a.y) * along / length)};
			};
			for (double along = 0.0; along < length && dash > 0.0;)
			{
				const double phase =
					std::fmod(std::fmod(a.x + frame.left + along, 2.0 * dash) + (2.0 * dash), 2.0 * dash);
				if (phase < dash)
				{
					const double end = std::min(length, along + (dash - phase));
					line(mesh, at(along), at(end), colour, width);
					along = end;
				}
				else
				{
					along += (2.0 * dash) - phase;
				}
			}
		}
		if (m_handles)
		{
			const Colour body = fill();
			for (const CurvePoint& handle : m_points)
			{
				const double size = std::round((handle.selected ? 7.0 : 5.0) * frame.dpRatio);
				const double px = x(handle.position);
				if (px < -size || px > right + size)
					continue;
				const double py = y(handle.value);
				quad(mesh, static_cast<float>(px - (size / 2.0)), static_cast<float>(py - (size / 2.0)),
					static_cast<float>(px + (size / 2.0)), static_cast<float>(py + (size / 2.0)),
					handle.selected ? colour : body);
			}
		}
		if (m_bendHandle && *m_bendHandle + 1 < m_points.size())
		{
			const CurvePoint& from = m_points[*m_bendHandle];
			const CurvePoint& to = m_points[*m_bendHandle + 1];
			const double px = x((from.position + to.position) / 2.0);
			const double py = y(from.value + ((to.value - from.value) * engine::automationBend(0.5, from.curve)));
			// A ring, apart from the points' squares: color around stroke-color.
			for (const auto& [dp, paint] : {std::pair{7.0, fill()}, std::pair{3.0, colour}})
			{
				const double size = std::round(dp * frame.dpRatio);
				quad(mesh, static_cast<float>(px - (size / 2.0)), static_cast<float>(py - (size / 2.0)),
					static_cast<float>(px + (size / 2.0)), static_cast<float>(py + (size / 2.0)), paint);
			}
		}
		meshes.push_back({std::move(mesh), {}});
	}

	void FadeLines::setLanes(std::vector<Lane> lanes)
	{
		m_lanes = std::move(lanes);
		changed();
	}

	void FadeLines::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		const Colour colour = stroke();
		const float width = strokeWidth();
		const Colour handle = fill();
		const double from = frame.from();
		const double to = frame.to();
		const double right = frame.right - frame.left;
		const Rml::Property* size = GetProperty("handle-size");
		const double handleSize = size == nullptr ? 0.0 : std::round(ResolveLength(size->GetNumericValue()));
		const float inset = eventInset();
		Rml::Mesh mesh;
		double top = 0.0; // dp
		for (const Lane& lane : m_lanes)
		{
			double y0 = std::round(top * frame.dpRatio);
			top += lane.height;
			double y1 = std::round(top * frame.dpRatio);
			if (y1 <= frame.top || y0 >= frame.bottom || y1 - y0 < 2.0)
				continue;
			// Off the lane's edges as <event-lanes> keeps events, if the lane is high enough to keep a pixel between
			// them.
			if (y1 - y0 > 2.0 * inset)
			{
				y0 += inset;
				y1 -= inset;
			}
			const auto y = [&](double gain) { return frame.y(y1 - (gain * (y1 - y0 - width)) - (width / 2.0)); };
			if (colour.alpha != 0 && width > 0.0F)
				for (const FadeLine& fade : lane.fades)
				{
					if (!(fade.length > 0.0) || fade.start + fade.length <= from || fade.start >= to)
						continue;
					// A piece every 2 pixels, cut to the frame.
					const double x0 = std::round(fade.start / frame.unitsPerPixel) - frame.left;
					const double x1 = std::round((fade.start + fade.length) / frame.unitsPerPixel) - frame.left;
					const double begin = std::max(x0, -2.0);
					const double end = std::min(x1, right + 2.0);
					const auto gain = [&](double x)
					{
						const double at = x1 > x0 ? (x - x0) / (x1 - x0) : 1.0;
						return engine::fadeGain(fade.curve, fade.in ? at : 1.0 - at);
					};
					Rml::Vector2<double> last{begin, y(gain(begin))};
					const auto pieces = static_cast<int64_t>(std::ceil((end - begin) / 2.0));
					for (int64_t i = 1; i <= pieces; ++i)
					{
						const double x = std::min(begin + (2.0 * static_cast<double>(i)), end);
						const Rml::Vector2<double> next{x, y(gain(x))};
						line(mesh, last, next, colour, width);
						last = next;
					}
				}
			if (colour.alpha != 0 && width > 0.0F)
				for (const VolumeLine& volume : lane.volumes)
				{
					if (!(volume.rate > 0.0) || volume.end <= from || volume.start >= to)
						continue;
					const double x0 = std::round(volume.start / frame.unitsPerPixel) - frame.left;
					const double x1 = std::round(volume.end / frame.unitsPerPixel) - frame.left;
					const double begin = std::max(x0, -2.0);
					const double end = std::min(x1, right + 2.0);
					const auto gain = [&](double x)
					{
						const double seconds = (x + frame.left) * frame.unitsPerPixel;
						const double clipFrame =
							static_cast<double>(volume.offset) + ((seconds - volume.start) * volume.rate);
						return std::clamp(
							volume.gain * engine::curveGain(volume.points, clipFrame) / g_volumeLineTop, 0.0, 1.0);
					};
					// A piece every 2 pixels, and one to each point, so that jumps stay upright.
					std::vector<double> xs;
					for (int64_t i = 0; begin + (2.0 * static_cast<double>(i)) < end; ++i)
						xs.push_back(begin + (2.0 * static_cast<double>(i)));
					for (const engine::GainPoint& point : volume.points)
					{
						const double x =
							std::round(
								(volume.start + (static_cast<double>(point.position - volume.offset) / volume.rate)) /
								frame.unitsPerPixel) -
							frame.left;
						if (x > begin && x < end)
							xs.insert(xs.end(), {x - 0.01, x});
					}
					xs.push_back(end);
					std::sort(xs.begin(), xs.end());
					for (size_t i = 1; i < xs.size(); ++i)
						line(mesh, {xs[i - 1], y(gain(xs[i - 1]))}, {xs[i], y(gain(xs[i]))}, colour, width);
					if (handle.alpha == 0 || !volume.handles)
						continue;
					for (size_t i = 0; i < volume.points.size(); ++i)
					{
						const engine::GainPoint& point = volume.points[i];
						const double seconds =
							volume.start + (static_cast<double>(point.position - volume.offset) / volume.rate);
						if (seconds < volume.start || seconds > volume.end)
							continue;
						const double x = std::round(seconds / frame.unitsPerPixel) - frame.left;
						const double at = y(std::clamp(volume.gain * point.gain / g_volumeLineTop, 0.0, 1.0));
						quad(mesh, static_cast<float>(x - (handleSize / 2.0)),
							static_cast<float>(at - (handleSize / 2.0)), static_cast<float>(x + (handleSize / 2.0)),
							static_cast<float>(at + (handleSize / 2.0)),
							std::find(volume.selected.begin(), volume.selected.end(), i) != volume.selected.end()
								? colour
								: handle);
					}
					if (const size_t bend = volume.bend.value_or(volume.points.size()); bend + 1 < volume.points.size())
					{
						const double position =
							static_cast<double>(volume.points[bend].position + volume.points[bend + 1].position) / 2.0;
						const double middle =
							volume.start + ((position - static_cast<double>(volume.offset)) / volume.rate);
						const double x = std::round(middle / frame.unitsPerPixel) - frame.left;
						const double at = y(gain(x));
						quad(mesh, static_cast<float>(x - (handleSize / 4.0)),
							static_cast<float>(at - (handleSize / 4.0)), static_cast<float>(x + (handleSize / 4.0)),
							static_cast<float>(at + (handleSize / 4.0)), handle);
					}
				}
			// Fade handles at the top of the lane, event volume controls at its bottom.
			if (handle.alpha != 0)
				for (const auto& [places, squareTop] :
					{std::pair{&lane.handles, y0}, std::pair{&lane.faders, y1 - handleSize}})
					for (const double at : *places)
						if (at >= from - (handleSize * frame.unitsPerPixel) &&
							at <= to + (handleSize * frame.unitsPerPixel))
						{
							const double x = std::round(at / frame.unitsPerPixel) - frame.left;
							quad(mesh, static_cast<float>(x - (handleSize / 2.0)), frame.y(squareTop),
								static_cast<float>(x + (handleSize / 2.0)), frame.y(squareTop + handleSize), handle);
						}
		}
		meshes.push_back({std::move(mesh), {}});
	}

	std::pair<double, int> decimalStep(double minimum)
	{
		if (!(minimum > 0.0) || !std::isfinite(minimum))
			return {1.0, 5};
		const double power = std::pow(10.0, std::floor(std::log10(minimum)));
		for (const auto& [factor, parts] : {std::pair<double, int>{1.0, 5}, {2.0, 4}, {5.0, 5}})
			if (factor * power >= minimum * (1.0 - 1e-9))
				return {factor * power, parts};
		return {10.0 * power, 5};
	}

	std::string decimalLabel(double position, double step)
	{
		const int decimals = step > 0.0 ? std::clamp(-static_cast<int>(std::floor(std::log10(step) + 1e-9)), 0, 9) : 0;
		std::array<char, 64> text{};
		std::snprintf(text.data(), text.size(), "%.*f", decimals, position);
		std::string written = text.data();
		if (written.find_first_not_of("-0.") == std::string::npos && written[0] == '-')
			written.erase(0, 1); // no "-0"
		return written;
	}

	void evenMarks(double from, double to, double step, int parts, const std::function<std::string(double)>& label,
		std::vector<RulerMark>& marks)
	{
		if (!(step > 0.0) || parts < 1 || !((to - from) / step <= 10000.0))
			return; // a scale that asks for more ticks than pixels
		for (auto k = static_cast<int64_t>(std::ceil(from / step)); static_cast<double>(k) * step < to; ++k)
		{
			const double major = static_cast<double>(k) * step;
			marks.push_back({major, label(major)});
			for (int part = 1; part < parts; ++part)
				marks.push_back({major + (step * part / parts), {}});
		}
	}

	RulerScale::RulerScale()
		: marks(
			  [](double from, double to, double minimum, std::vector<RulerMark>& marks)
			  {
				  const auto [step, parts] = decimalStep(minimum);
				  evenMarks(
					  from, to, step, parts, [step = step](double position) { return decimalLabel(position, step); },
					  marks);
			  })
	{
	}

	void Ruler::setScale(RulerScale scale)
	{
		m_scale = std::move(scale);
		changed();
	}

	void Ruler::OnRender()
	{
		followFont();
		Canvas::OnRender();
	}

	void Ruler::build(const Frame& frame, Rml::TexturedMeshList& meshes)
	{
		if (!m_scale.marks)
			return;
		const Rml::FontFaceHandle font = GetFontFaceHandle();
		Rml::FontEngineInterface& fonts = *Rml::GetFontEngineInterface();
		const Rml::ComputedValues& computed = GetComputedValues();
		const Rml::TextShapingContext shaping{
			computed.language(), computed.direction(), computed.font_kerning(), computed.letter_spacing()};
		// Labels at least their width and an em apart: four ems at first, then as wide as the widest label asks.
		const double em = computed.font_size();
		std::vector<RulerMark> marks;
		double minimum = 4.0 * em * frame.unitsPerPixel;
		for (int attempt = 0; attempt < 3; ++attempt)
		{
			marks.clear();
			m_scale.marks(frame.from(), frame.to(), minimum, marks);
			double widest = 0.0;
			if (font != 0)
				for (const RulerMark& mark : marks)
					if (!mark.label.empty())
						widest = std::max(widest, static_cast<double>(fonts.GetStringWidth(font, mark.label, shaping)));
			const double needed = (widest + em) * frame.unitsPerPixel;
			if (needed <= minimum * (1.0 + 1e-9))
				break;
			minimum = needed;
		}

		const Colour ticks = stroke();
		const float width = strokeWidth();
		const Colour text = fill();
		const float y0 = frame.y(0.0);
		Rml::Mesh lines;
		Rml::TexturedMeshList labels;
		const float baseline = font == 0 ? 0.0F : static_cast<float>(fonts.GetFontMetrics(font).ascent);
		const bool drawTicks = width > 0.0F && ticks.alpha != 0;
		for (const RulerMark& mark : marks)
		{
			const float x = frame.x(mark.position);
			if (mark.label.empty())
			{
				if (drawTicks)
					quad(lines, x, y0 + std::round(frame.size.y * 0.75F), x + width, y0 + frame.size.y, ticks);
				continue;
			}
			if (drawTicks)
				quad(lines, x, y0, x + width, y0 + frame.size.y, ticks);
			if (font != 0)
				fonts.GenerateString(*GetRenderManager(), font, 0, mark.label,
					{x + width + std::round(static_cast<float>(em) / 4.0F), y0 + std::round(baseline)}, text,
					computed.opacity(), shaping, labels);
		}
		meshes.push_back({std::move(lines), {}});
		std::move(labels.begin(), labels.end(), std::back_inserter(meshes));
	}
}
