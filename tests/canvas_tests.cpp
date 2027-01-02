// SPDX-License-Identifier: GPL-3.0-or-later
// The canvas elements (#55) on the fake window system: what geometry they build from their data, and when they build
// it. tests/window_tests.cpp draws them through SDL_GPU and checks their pixels; tests/bench/canvas_bench.cpp times
// them.
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "ui/canvas.h"
#include "ui/fonts.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/FontEngineInterface.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/TextShapingContext.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using std::chrono::milliseconds;

namespace
{
	// The fake UI with one window at a monitor scale of 1, so a dp is a pixel, or at the scale given.
	struct OneWindow
	{
		explicit OneWindow(float monitorScale = 1.0F)
			: ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, monitorScale}}}
		{
		}

		static ui::WindowSpec spec()
		{
			ui::WindowSpec spec;
			spec.bounds = ui::Rect{0, 0, 1200, 800};
			return spec;
		}

		// Shows body in a document with the style sheet style.
		Rml::ElementDocument& show(const std::string& style, const std::string& body) const
		{
			Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(
				"<rml><head><style>body { margin: 0; } event-lanes, event-names, part-contents, waveform, curve, ruler "
				"{ display: block; } " +
				style + "</style></head><body>" + body + "</body></rml>");
			REQUIRE(document != nullptr);
			document->Show();
			return *document;
		}

		template <typename T> T& element(const char* id) const
		{
			auto* found = dynamic_cast<T*>(window.context().GetDocument(0)->GetElementById(id));
			REQUIRE(found != nullptr);
			return *found;
		}

		// Draws a frame; returns the vertices of the geometry compiled for it.
		std::vector<Rml::Vertex> draw()
		{
			const size_t before = ui.renderer.compiledGeometry().size();
			window.requestRender();
			ui.shell.step(milliseconds(0));
			std::vector<Rml::Vertex> vertices;
			const auto& compiled = ui.renderer.compiledGeometry();
			for (size_t i = before; i < compiled.size(); ++i)
				vertices.insert(vertices.end(), compiled[i].begin(), compiled[i].end());
			return vertices;
		}

		test::FakeUi ui;
		ui::Window& window = ui.shell.open(spec());
	};

	using Colour = Rml::ColourbPremultiplied;
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	size_t count(const std::vector<Rml::Vertex>& vertices, Colour colour)
	{
		return static_cast<size_t>(
			std::count_if(vertices.begin(), vertices.end(), [&](const Rml::Vertex& v) { return v.colour == colour; }));
	}

	// A color of the default theme by its name in the theme's tokens.
	Colour token(const char* name)
	{
		const std::string text = gnubase::test::readText(
			std::filesystem::path(GNUBASE_RESOURCES_DIR) / "themes" / "gnubase" / "tokens.json");
		const auto part = [color = nlohmann::json::parse(text).at(name).get<std::string>()](size_t at)
		{ return static_cast<uint8_t>(std::stoi(color.substr(at, 2), nullptr, 16)); };
		return {part(1), part(3), part(5), 255};
	}

	// The extent of the vertices of one colour: left, top, right, bottom.
	std::vector<float> extent(const std::vector<Rml::Vertex>& vertices, Colour colour)
	{
		std::vector<float> box{1e9F, 1e9F, -1e9F, -1e9F};
		for (const Rml::Vertex& v : vertices)
			if (v.colour == colour)
				box = {std::min(box[0], v.position.x), std::min(box[1], v.position.y), std::max(box[2], v.position.x),
					std::max(box[3], v.position.y)};
		return box;
	}

	// 100 tracks of 100 events: each 600 units long, one every 1000 units, a little later on every track.
	std::vector<ui::EventLanes::Lane> tracks()
	{
		std::vector<ui::EventLanes::Lane> lanes(100);
		for (size_t track = 0; track < lanes.size(); ++track)
		{
			lanes[track].height = 60.0F;
			for (int i = 0; i < 100; ++i)
				lanes[track].events.push_back({(i * 1000.0) + static_cast<double>((track * 37) % 400), 600.0});
		}
		return lanes;
	}

	Colour red()
	{
		return {255, 0, 0, 255};
	}

	Colour green()
	{
		return {0, 255, 0, 255};
	}

	Colour blue()
	{
		return {0, 0, 255, 255};
	}
}

TEST_CASE("documents get the canvas elements, with the style properties they draw with", "[unit]")
{
	OneWindow fixture;
	fixture.show("event-lanes { stroke-color: #0000ff; stroke-width: 3dp; }",
		R"(<event-lanes id="lanes"/><waveform id="wave"/><curve id="curve"/><ruler id="ruler"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	fixture.element<ui::Waveform>("wave");
	fixture.element<ui::Curve>("curve");
	fixture.element<ui::Ruler>("ruler");
	fixture.draw();
	const Rml::Property* stroke = lanes.GetProperty("stroke-color");
	REQUIRE(stroke != nullptr);
	CHECK(stroke->Get<Rml::Colourb>() == Rml::Colourb(0, 0, 255, 255));
	const Rml::Property* width = lanes.GetProperty("stroke-width");
	REQUIRE(width != nullptr);
	CHECK(lanes.ResolveLength(width->GetNumericValue()) == 3.0F);
	// How colors that are user data show (#1312): by default as before.
	const Rml::Property* opacity = lanes.GetProperty("own-fill-opacity");
	REQUIRE(opacity != nullptr);
	CHECK(opacity->Get<float>() == 1.0F);
	const Rml::Property* tint = lanes.GetProperty("own-color-tint");
	REQUIRE(tint != nullptr);
	CHECK(tint->unit == Rml::Unit::KEYWORD);
	const Rml::Property* inset = lanes.GetProperty("event-inset");
	REQUIRE(inset != nullptr);
	CHECK(lanes.ResolveLength(inset->GetNumericValue()) == 0.0F);
}

TEST_CASE("fade lines draw their handles in color, as large as handle-size", "[unit]")
{
	OneWindow fixture;
	fixture.show("fade-lines { display: block; width: 400dp; height: 100dp; color: #ff0000; }",
		R"(<fade-lines id="fades" scale="10"/>)");
	auto& fades = fixture.element<ui::FadeLines>("fades");
	fades.setLanes({{40.0F, {}, {1000.0}, {}, {}}});
	// 6 dp by default, centered on the handle's place.
	const std::vector<float> small = extent(fixture.draw(), red());
	CHECK(small[2] - small[0] == 6.0F);
	CHECK(small[3] - small[1] == 6.0F);
	fades.SetAttribute("style", "handle-size: 10dp");
	const std::vector<float> large = extent(fixture.draw(), red());
	CHECK(large[2] - large[0] == 10.0F);
	CHECK(large[3] - large[1] == 10.0F);
	CHECK(large[0] + large[2] == small[0] + small[2]);
	CHECK(large[1] == small[1]); // at the top of the lane
	// An event volume control at the bottom of the lane, the same size.
	fades.setLanes({{40.0F, {}, {}, {}, {1000.0}}});
	const std::vector<float> fader = extent(fixture.draw(), red());
	CHECK(fader[2] - fader[0] == 10.0F);
	CHECK(fader[3] - large[1] == 40.0F);
}

TEST_CASE("fade lines, volume lines and their handles keep event-inset off the lane's edges", "[unit]")
{
	// #1332: the lines, handles and volume controls stay inside the inset events as the events themselves do.
	OneWindow fixture;
	fixture.show("fade-lines { display: block; width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; handle-size: 6dp; }",
		R"(<fade-lines id="fades" scale="10"/>)");
	auto& fades = fixture.element<ui::FadeLines>("fades");
	ui::VolumeLine volume{0.0, 4000.0, 1.0, 0, 1.0, {{2000, 1.0, 0.0}}, false, {}, std::nullopt};
	fades.setLanes({{40.0F, {{0.0, 10.0, engine::Fade{}, true}}, {1000.0}, {volume}, {2000.0}}});
	const std::vector<Rml::Vertex> before = fixture.draw();
	const std::vector<float> handle = extent(before, red());
	const std::vector<float> line = extent(before, blue());
	fades.SetAttribute("style", "event-inset: 3dp");
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	const std::vector<float> insetHandle = extent(vertices, red());
	const std::vector<float> insetLine = extent(vertices, blue());
	CHECK(insetHandle[1] == Approx(handle[1] + 3.0F)); // handle at the inset top
	CHECK(insetHandle[3] == Approx(handle[3] - 3.0F)); // volume control at the inset bottom
	CHECK(insetLine[1] == Approx(line[1] + 3.0F).margin(0.05F));
	CHECK(insetLine[3] == Approx(line[3] - 3.0F).margin(0.05F));
}

TEST_CASE("a volume line's bend handle is a square in color half way between its points", "[unit]")
{
	OneWindow fixture;
	fixture.show("fade-lines { display: block; width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<fade-lines id="fades" scale="10"/>)");
	auto& fades = fixture.element<ui::FadeLines>("fades");
	ui::VolumeLine line{0.0, 4000.0, 1.0, 0, 1.0, {{1000, 1.0, 0.0}, {3000, 1.0, 0.0}}, true, {}, std::nullopt};
	fades.setLanes({{40.0F, {}, {}, {line}, {}}});
	const std::vector<float> points = extent(fixture.draw(), red()); // the points' squares, 6 dp
	line.bend = 0;
	fades.setLanes({{40.0F, {}, {}, {line}, {}}});
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) == 12);
	CHECK(extent(vertices, red()) == points); // between them, no higher or lower on the level line
}

TEST_CASE("event lanes fill events with color, outlined by stroke-color, in their lanes", "[unit]")
{
	OneWindow fixture;
	fixture.show(
		"event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 2dp; }"
		"event-lanes.muted { color: #00ff00; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	lanes.setLanes({{20.0F, {{1000.0, 500.0}}}, {30.0F, {{2000.0, 1000.0}}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	// Per event a fill and an outline ring: 50 by 20 pixels and 100 by 30, outlines 2 pixels wide.
	CHECK(count(vertices, red()) == 8);
	CHECK(count(vertices, blue()) == 16);
	std::vector<float> fill = extent(vertices, red());
	CHECK(fill[2] - fill[0] == 196.0F); // from the first event's fill to the second's
	CHECK(fill[3] - fill[1] == 46.0F);

	// A change of style builds them again with the new colors; without an outline there is no ring.
	lanes.SetClass("muted", true);
	vertices = fixture.draw();
	CHECK(count(vertices, green()) == 8);
	CHECK(count(vertices, red()) == 0);
	lanes.SetAttribute("style", "stroke-width: 0px");
	vertices = fixture.draw();
	CHECK(count(vertices, blue()) == 0);
	fill = extent(vertices, green());
	CHECK(fill[2] - fill[0] == 200.0F);
	CHECK(fill[3] - fill[1] == 50.0F);
}

TEST_CASE("event-radius rounds events' corners inside their box", "[unit]")
{
	// #3365: the body and its outline keep the event's extent, and no vertex lies in the box's corners.
	OneWindow fixture;
	fixture.show("event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 1dp; "
				 "event-radius: 4dp; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	lanes.setLanes({{20.0F, {{1000.0, 500.0}}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	const std::vector<float> outline = extent(vertices, blue());
	CHECK(outline[2] - outline[0] == Approx(50.0F));
	CHECK(outline[3] - outline[1] == Approx(20.0F));
	const std::vector<float> body = extent(vertices, red());
	CHECK(body[2] - body[0] == Approx(48.0F));
	CHECK(body[3] - body[1] == Approx(18.0F));
	for (const Rml::Vertex& vertex : vertices)
	{
		if (vertex.colour != blue())
			continue;
		const float across = std::min(vertex.position.x - outline[0], outline[2] - vertex.position.x);
		const float down = std::min(vertex.position.y - outline[1], outline[3] - vertex.position.y);
		CHECK(across + down > 1.0F); // 4 * (2 - sqrt 2) is 2.3 on the arc's middle
	}

	// An event too narrow for the radius keeps its width; without a radius it is a plain rectangle.
	lanes.setLanes({{20.0F, {{1000.0, 30.0}}}});
	vertices = fixture.draw();
	const std::vector<float> narrow = extent(vertices, blue());
	CHECK(narrow[2] - narrow[0] == Approx(3.0F));
	lanes.SetAttribute("style", "event-radius: 0px");
	vertices = fixture.draw();
	CHECK(count(vertices, red()) == 4);
	CHECK(count(vertices, blue()) == 8);
}

TEST_CASE("event names have a plate in stroke-color behind them", "[unit]")
{
	// #3365: so that a name reads over its event's waveform; as wide as the name with a margin, never past the event.
	OneWindow fixture;
	ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
	fixture.show("event-names { width: 400dp; height: 100dp; font-family: Inter; font-size: 12dp; color: #ffffff; "
				 "stroke-color: #0000ff; }",
		R"(<event-names id="names" scale="10"/>)");
	auto& names = fixture.element<ui::EventNames>("names");
	names.setLanes({{40.0F, {{1000.0, 2000.0, "Bass"}}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	const Colour white{255, 255, 255, 255};
	REQUIRE(count(vertices, white) == 4 * 4);
	REQUIRE(count(vertices, blue()) == 4);
	const std::vector<float> text = extent(vertices, white);
	const std::vector<float> plate = extent(vertices, blue());
	CHECK(plate[0] < text[0]);
	CHECK(plate[1] <= text[1]);
	CHECK(plate[2] > text[2]);
	CHECK(plate[3] >= text[3]);
	CHECK(plate[2] - plate[0] < 60.0F);

	names.SetAttribute("style", "stroke-color: transparent");
	vertices = fixture.draw();
	CHECK(count(vertices, white) == 4 * 4);
	CHECK(count(vertices, blue()) == 0);
}

TEST_CASE("a knob shows its value as an arc on its ring, from the middle of a scale that has one", "[unit]")
{
	// #3365: 270 degrees around the knob, which starts at the bottom left.
	OneWindow fixture;
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::registerWidgets(fixture.ui.rmlui, strings);
	fixture.show("knob { display: inline-block; position: relative; width: 80dp; height: 80dp; } "
				 "knob-arc { position: absolute; left: 0; top: 0; width: 100%; height: 100%; color: #0000ff; }",
		R"(<knob id="knob" min="-100" max="100" value="0"/>)");
	auto& knob = fixture.element<Rml::Element>("knob");
	CHECK(count(fixture.draw(), blue()) == 0); // centred: nothing to show
	const auto arc = [&](const char* value)
	{
		knob.SetAttribute("value", value);
		return extent(fixture.draw(), blue());
	};
	const std::vector<float> right = arc("100");
	const std::vector<float> left = arc("-100");
	// From the top to either side: one ends about where the other starts.
	CHECK(right[0] == Approx(left[2]).margin(1.0));
	CHECK(right[2] - right[0] == Approx(left[2] - left[0]).margin(1.0));
	CHECK(right[2] - right[0] > 30.0F);

	// A scale from 0 up starts at its least value: the whole ring at the top, as wide as both sides.
	knob.SetAttribute("min", "0");
	const std::vector<float> whole = arc("99.9");
	CHECK(whole[0] == Approx(left[0]).margin(1.0));
	CHECK(whole[2] == Approx(right[2]).margin(1.0));

	// A MIDI channel's pan, from 0 to 127, is centred at its default.
	fixture.show("knob { display: inline-block; position: relative; width: 80dp; height: 80dp; } "
				 "knob-arc { position: absolute; left: 0; top: 0; width: 100%; height: 100%; color: #00ff00; }",
		R"(<knob unit="pan" min="0" max="127" default="64" value="64"/>)");
	CHECK(count(fixture.draw(), green()) == 0);
}

TEST_CASE("an event with a color of its own is filled with it, outlined by stroke-color", "[unit]")
{
	OneWindow fixture;
	fixture.show(
		"event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 2dp; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	// The second event's own color (#94): user data, drawn instead of the style sheet's color.
	ui::TimeSpan own{2000.0, 1000.0};
	own.color = 0x00ff00ff;
	lanes.setLanes({{20.0F, {{1000.0, 500.0}, own}}});
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) == 4);
	CHECK(count(vertices, green()) == 4);
	CHECK(count(vertices, blue()) == 16);
	const std::vector<float> fill = extent(vertices, green());
	CHECK(fill[2] - fill[0] == 96.0F);
}

TEST_CASE("the style sheet decides how an event's own color shows: its body's opacity and its outline's tint", "[unit]")
{
	// The default theme tints events in their colors (#1312): a translucent body, an outline in a lighter shade.
	OneWindow fixture;
	fixture.show("event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 2dp;"
				 " own-fill-opacity: 0.5; own-color-tint: #ffffff80; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	ui::TimeSpan own{2000.0, 1000.0};
	own.color = 0x00ff00ff;
	lanes.setLanes({{20.0F, {{1000.0, 500.0}, own}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	// The event without a color of its own shows as before: the style sheet's color, outlined by stroke-color.
	CHECK(count(vertices, red()) == 4);
	CHECK(count(vertices, blue()) == 8);
	// The other: its color at half opacity, outlined by its color with half of white over it.
	CHECK(count(vertices, Rml::Colourb(0, 255, 0, 128).ToPremultiplied()) == 4);
	CHECK(count(vertices, Colour{128, 255, 128, 255}) == 8);

	// A transparent tint outlines it in its own color; opacities beyond 0 to 1 are clamped.
	lanes.SetAttribute("style", "own-color-tint: transparent; own-fill-opacity: 3");
	vertices = fixture.draw();
	CHECK(count(vertices, green()) == 12);
	lanes.SetAttribute("style", "own-color-tint: #ffffff80; own-fill-opacity: -1");
	vertices = fixture.draw();
	CHECK(count(vertices, Colour{0, 0, 0, 0}) == 0); // a transparent body isn't drawn
	CHECK(count(vertices, Colour{128, 255, 128, 255}) == 8);

	// The element's opacity applies to both.
	lanes.SetAttribute("style", "opacity: 0.5; own-color-tint: #ffffff80; own-fill-opacity: 1");
	vertices = fixture.draw();
	CHECK(count(vertices, Rml::Colourb(0, 255, 0, 255).ToPremultiplied(0.5F)) == 4);
	CHECK(count(vertices, Rml::Colourb(128, 255, 128, 255).ToPremultiplied(0.5F)) == 8);
}

TEST_CASE("an own-color-tint outlines events with a color in stroke-width, also without a stroke-color", "[unit]")
{
	// #1332: the tint alone decides that events with a color are outlined; events without one follow stroke-color.
	OneWindow fixture;
	fixture.show("event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: transparent;"
				 " stroke-width: 2dp; own-color-tint: #ffffff80; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	ui::TimeSpan own{2000.0, 1000.0};
	own.color = 0x00ff00ffU;
	lanes.setLanes({{20.0F, {{1000.0, 500.0}, own}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	const Colour tinted{128, 255, 128, 255};
	CHECK(count(vertices, red()) == 4); // no outline
	CHECK(count(vertices, tinted) == 8);
	std::vector<float> ring = extent(vertices, tinted);
	CHECK(ring[2] - ring[0] == 100.0F);
	CHECK(ring[3] - ring[1] == 20.0F);
	// The ring is stroke-width (2 pixels) wide: the event's body sits that far inside it on every side.
	const std::vector<float> body = extent(vertices, green());
	CHECK(body[0] - ring[0] == 2.0F);
	CHECK(ring[2] - body[2] == 2.0F);
	CHECK(body[1] - ring[1] == 2.0F);
	CHECK(ring[3] - body[3] == 2.0F);

	// An event reaching beyond the built frame (a view's width on each side: 1200 pixels) ends the drawn outline's
	// width and a pixel outside it, so that outline stays out of view there.
	ui::TimeSpan wide{-1e6, 2e6};
	wide.color = 0x00ff00ffU;
	lanes.setLanes({{20.0F, {wide}}});
	vertices = fixture.draw();
	ring = extent(vertices, tinted);
	CHECK(ring[0] == -3.0F);
	CHECK(ring[2] == 1203.0F);
}

TEST_CASE("event-inset keeps events off their lanes' top and bottom edges", "[unit]")
{
	OneWindow fixture;
	fixture.show("event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 0;"
				 " event-inset: 3dp; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	lanes.setLanes({{20.0F, {{1000.0, 500.0}}}, {30.0F, {{2000.0, 1000.0}}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	// From 3 below the first lane's top to 3 above the second lane's bottom: 50 - 6.
	std::vector<float> fill = extent(vertices, red());
	CHECK(fill[3] - fill[1] == 44.0F);
	CHECK(count(vertices, red()) == 8);

	// A lane too low to keep the room shows its events at its full height.
	lanes.setLanes({{6.0F, {{1000.0, 500.0}}}});
	vertices = fixture.draw();
	fill = extent(vertices, red());
	CHECK(fill[3] - fill[1] == 6.0F);
	lanes.setLanes({{7.0F, {{1000.0, 500.0}}}});
	vertices = fixture.draw();
	fill = extent(vertices, red());
	CHECK(fill[3] - fill[1] == 1.0F);
}

TEST_CASE("event lanes build only the events around the view, and scrolling within that only moves them", "[unit]")
{
	// 10,000 events on 100 tracks, ten views wide and ten high: building one view and its surroundings takes the
	// events of about three by three views.
	OneWindow fixture;
	fixture.show(
		"event-lanes { width: 1000dp; height: 600dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 1dp; }",
		R"(<event-lanes id="lanes" scale="10" start="20000" scroll-top="1200"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	lanes.setLanes(tracks());
	const std::vector<Rml::Vertex> built = fixture.draw();
	CHECK(lanes.builds() == 1);
	const size_t events = count(built, red()) / 4;
	CHECK(events > 0);
	CHECK(events <= 31 * 31); // 31 events per lane in 3000 dp, 31 lanes of 60 dp in 1800 dp
	CHECK(count(built, blue()) == events * 8);

	// Scrolling less than a view's width or height moves what's built.
	for (int frame = 1; frame <= 99; ++frame)
	{
		lanes.SetAttribute("start", std::to_string(20000 + (frame * 100)));
		lanes.SetAttribute("scroll-top", std::to_string(1200 + (frame * 5)));
		CHECK(fixture.draw().empty());
	}
	CHECK(lanes.builds() == 1);
	lanes.SetAttribute("start", "30100");
	CHECK(count(fixture.draw(), red()) / 4 <= 31 * 31);
	CHECK(lanes.builds() == 2);
	lanes.SetAttribute("scroll-top", "2400");
	fixture.draw();
	CHECK(lanes.builds() == 3);

	// Zooming, resizing and new data build again.
	lanes.SetAttribute("scale", "20");
	fixture.draw();
	CHECK(lanes.builds() == 4);
	lanes.SetAttribute("style", "width: 900dp");
	fixture.draw();
	CHECK(lanes.builds() == 5);
	lanes.setLanes({});
	CHECK(fixture.draw().empty());
	CHECK(lanes.builds() == 6);
}

TEST_CASE("a waveform shows in each pixel the peaks of the columns it covers", "[unit]")
{
	OneWindow fixture;
	fixture.show("waveform { width: 4dp; height: 40dp; color: #00ff00; }", R"(<waveform id="wave" scale="100"/>)");
	auto& wave = fixture.element<ui::Waveform>("wave");
	// Eight columns over four pixels: each pixel shows the smallest low and the largest high of two.
	ui::PeakColumns peaks;
	peaks.low = {-32767, 0, -16384, -16384, 0, 0, 0, -8192};
	peaks.high = {0, 0, 16384, 0, 0, 0, 8192, 0};
	wave.setPeaks({0.0, 400.0}, {peaks});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	REQUIRE(vertices.size() == 16);
	// Pixel by pixel, as top and bottom of the quad: full scale reaches the edges, silence is a line one pixel high.
	// Builds reach one view above the element, and vertices count from there: the element's top is at 40.
	const std::vector<std::pair<float, float>> expected{{60.0F, 80.0F}, {50.0F, 70.0F}, {60.0F, 61.0F}, {55.0F, 65.0F}};
	std::vector<std::pair<float, float>> actual;
	for (size_t quad = 0; quad < 4; ++quad)
	{
		float top = 1e9F;
		float bottom = -1e9F;
		for (size_t v = quad * 4; v < (quad + 1) * 4; ++v)
		{
			top = std::min(top, vertices[v].position.y);
			bottom = std::max(bottom, vertices[v].position.y);
		}
		actual.emplace_back(top, bottom);
	}
	CHECK(actual == expected);

	// Two channels share the height, the first above.
	wave.setPeaks({0.0, 400.0}, {peaks, peaks});
	vertices = fixture.draw();
	CHECK(vertices.size() == 32);
	CHECK(extent(vertices, green())[1] == 45.0F); // the first channel's 16384 at a quarter of its 20
	CHECK(extent(vertices, green())[3] == 80.0F); // the second channel's -32767 at the bottom
}

TEST_CASE("a waveform is drawn with the volume and volume curve of its event", "[unit]")
{
	// Reference manual pp. 399, 402: the waveform image follows the event volume and its curve.
	OneWindow fixture;
	fixture.show("waveform { width: 4dp; height: 40dp; color: #00ff00; }", R"(<waveform id="wave" scale="100"/>)");
	auto& wave = fixture.element<ui::Waveform>("wave");
	ui::PeakColumns peaks;
	peaks.low.assign(8, -32767);
	peaks.high.assign(8, 32767);
	wave.setPeaks({0.0, 400.0}, {peaks});
	// At half the gain up to 200 seconds, a quarter after it: a clip frame a second from the event's start at 0.
	wave.setVolume({0.0, 400.0, 1.0, 0, 0.5, {{200, 1.0, 0.0}, {200, 0.5, 0.0}}, false, {}, std::nullopt});
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	// Two quads, each widened over two pixels; the element's 40 dp start at 40.
	REQUIRE(vertices.size() == 8);
	const auto extentOf = [&vertices](size_t quad)
	{
		float top = 1e9F;
		float bottom = -1e9F;
		for (size_t v = quad * 4; v < (quad + 1) * 4; ++v)
		{
			top = std::min(top, vertices[v].position.y);
			bottom = std::max(bottom, vertices[v].position.y);
		}
		return std::pair{top, bottom};
	};
	CHECK(extentOf(0) == std::pair{50.0F, 70.0F});
	CHECK(extentOf(1) == std::pair{55.0F, 65.0F});
}

TEST_CASE("a waveform with a color of its own shows in it when the style sheet tints own colors", "[unit]")
{
	// An audio event's waveform in its event's color (#1312).
	OneWindow fixture;
	fixture.show("waveform { width: 4dp; height: 40dp; color: #00ff00; }", R"(<waveform id="wave" scale="100"/>)");
	auto& wave = fixture.element<ui::Waveform>("wave");
	ui::PeakColumns peaks;
	peaks.low = {-100, -100, -100, -100};
	peaks.high = {100, 100, 100, 100};
	ui::TimeSpan span{0.0, 400.0};
	span.color = 0xff0000ffU;
	wave.setPeaks(span, {peaks});
	// By default (own-color-tint none) in the style sheet's color, as before.
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, green()) == 4); // one quad: every pixel the same
	wave.SetAttribute("style", "own-color-tint: #ffffff80");
	vertices = fixture.draw();
	CHECK(count(vertices, green()) == 0);
	CHECK(count(vertices, Colour{255, 128, 128, 255}) == 4);
	// A new color for the same peaks, as when the event's or its track's color changes.
	wave.setColor(0x0000ffffU);
	vertices = fixture.draw();
	CHECK(count(vertices, Colour{128, 128, 255, 255}) == 4);
	CHECK(wave.channels().size() == 1);
	// Without an own color, the style sheet's.
	wave.setPeaks({0.0, 400.0}, {peaks});
	CHECK(count(fixture.draw(), green()) == 4);
}

TEST_CASE("a waveform keeps event-inset off its lane's edges inside its padding, unless the lane is too low", "[unit]")
{
	// #1332: a <waveform> is as high as its lane and takes event-inset as <event-lanes> does, so that it stays inside
	// its event; its padding comes from the shared style sheet.
	OneWindow fixture;
	fixture.show("waveform { width: 4dp; height: 40dp; box-sizing: border-box; padding: 2dp 0; color: #00ff00;"
				 " event-inset: 3dp; }",
		R"(<waveform id="wave" scale="100"/>)");
	auto& wave = fixture.element<ui::Waveform>("wave");
	ui::PeakColumns peaks;
	peaks.low = {-32767, -32767, -32767, -32767};
	peaks.high = {32767, 32767, 32767, 32767};
	wave.setPeaks({0.0, 400.0}, {peaks});
	// Builds reach a view's height above the content, 36 here: the lane from 34 to 74, the waveform 3 and 2 inside it.
	std::vector<float> drawn = extent(fixture.draw(), green());
	CHECK(drawn[1] == 39.0F);
	CHECK(drawn[3] == 69.0F);

	// A lane no higher than twice the inset, as events drop their inset there, or one that would leave the waveform
	// no pixel: the padding only. Heights 6 and 7 leave content of 2 and 3, 10 leaves content 6 and area 0.
	for (const int height : {6, 7, 10})
	{
		INFO(height);
		wave.SetAttribute("style", "height: " + std::to_string(height) + "dp");
		const float content = static_cast<float>(height) - 4.0F;
		drawn = extent(fixture.draw(), green());
		CHECK(drawn[1] == content);
		CHECK(drawn[3] == 2.0F * content);
	}

	// A lane that leaves exactly one pixel (content 7, minus the inset on both sides) keeps the inset.
	wave.SetAttribute("style", "height: 11dp");
	drawn = extent(fixture.draw(), green());
	CHECK(drawn[1] == 10.0F);
	CHECK(drawn[3] == 11.0F);
}

TEST_CASE("in the default theme a full-scale waveform stays inside its event's body", "[unit]")
{
	// The theme keeps events off their lanes' edges, and waveforms off them by the same event-inset (#1312, #1332).
	OneWindow fixture;
	std::ifstream file(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "themes" / "gnubase" / "theme.rcss");
	REQUIRE(file);
	const std::string theme{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	fixture.ui.shell.setTheme("gnubase");
	fixture.show(theme +
			" event-lanes, waveform { position: absolute; left: 0; top: 0; width: 4dp; height: 40dp;"
			" box-sizing: border-box; } waveform { padding: 2dp 0; }", // and the shared style sheet's padding
		R"(<div class="event-display"><div class="event-area"><event-lanes id="lanes" class="events" scale="100"/>)"
		R"(<div class="waveforms"><waveform id="wave" scale="100"/></div></div></div>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	auto& wave = fixture.element<ui::Waveform>("wave");
	ui::TimeSpan event{0.0, 400.0};
	event.color = 0x00ff00ffU;
	lanes.setLanes({{40.0F, {event}}});
	ui::PeakColumns peaks;
	peaks.low = {-32768, -32768, -32768, -32768};
	peaks.high = {32767, 32767, 32767, 32767};
	wave.setPeaks({0.0, 400.0, 0xff0000ffU}, {peaks});
	const std::vector<Rml::Vertex> vertices = fixture.draw();

	// Canvases build around their view, a view's height above it: from vertex to element coordinates.
	const auto top = [](Rml::Element& element, float y)
	{
		const Rml::Box& box = element.GetBox();
		return y - box.GetSize(Rml::BoxArea::Content).y + box.GetPosition(Rml::BoxArea::Content).y;
	};
	const std::vector<float> body = extent(vertices, Colour{0, 115, 0, 115});   // green at the theme's opacity
	const std::vector<float> line = extent(vertices, Colour{255, 89, 89, 255}); // red tinted
	REQUIRE(body[1] < body[3]);
	REQUIRE(line[1] < line[3]);
	CHECK(top(lanes, body[1]) == 3.0F); // inside the outline, 2 off the lane's edges
	CHECK(top(lanes, body[3]) == 37.0F);
	CHECK(top(wave, line[1]) > top(lanes, body[1]));
	CHECK(top(wave, line[3]) < top(lanes, body[3]));
}

TEST_CASE("in the default theme selected events are lit over their tint, in their events' boxes", "[unit]")
{
	// #1312: the selection overlay is translucent, so the event's own color shows through, and inset as the events.
	OneWindow fixture;
	std::ifstream file(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "themes" / "gnubase" / "theme.rcss");
	REQUIRE(file);
	const std::string theme{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	fixture.ui.shell.setTheme("gnubase");
	fixture.show(theme + " event-lanes { position: absolute; left: 0; top: 0; width: 4dp; height: 40dp; }",
		R"(<div class="event-display"><div class="event-area"><event-lanes id="events" class="events" scale="100"/>)"
		R"(<event-lanes id="selected" class="selected-events" scale="100"/></div></div>)");
	ui::TimeSpan event{0.0, 400.0};
	event.color = 0x00ff00ffU;
	fixture.element<ui::EventLanes>("events").setLanes({{40.0F, {event}}});
	fixture.element<ui::EventLanes>("selected").setLanes({{40.0F, {{0.0, 400.0}}}}); // the overlay has no color
	const std::vector<Rml::Vertex> vertices = fixture.draw();

	// The event's body in its color at the theme's opacity, inside its outline 2 off the lane's edges.
	const std::vector<float> body = extent(vertices, Colour{0, 115, 0, 115});
	REQUIRE(body[1] < body[3]);
	// The overlay: translucent white in the same box, outlined in the text color where the event is.
	std::vector<Rml::Vertex> light;
	std::copy_if(vertices.begin(), vertices.end(), std::back_inserter(light),
		[](const Rml::Vertex& v) { return v.colour.alpha == 0x29; });
	REQUIRE(!light.empty());
	const Colour lit = light.front().colour;
	CHECK(extent(vertices, lit) == body);
	const std::vector<float> ring = extent(vertices, token("text"));
	CHECK(ring[1] == body[1] - 1.0F);
	CHECK(ring[3] == body[3] + 1.0F);
}

TEST_CASE("the default theme outlines selected events wider and in the danger color with Highlight Borders", "[unit]")
{
	// #1830: the class changes the selected events' outline itself, not only the display's state.
	OneWindow fixture;
	std::ifstream file(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "themes" / "gnubase" / "theme.rcss");
	REQUIRE(file);
	const std::string theme{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	fixture.ui.shell.setTheme("gnubase");
	Rml::ElementDocument& document = fixture.show(
		theme + " event-lanes { position: absolute; left: 0; top: 0; width: 40dp; height: 40dp; }",
		R"(<div class="event-display"><div class="event-area"><event-lanes id="selected" class="selected-events" scale="10"/></div></div>)");
	fixture.element<ui::EventLanes>("selected").setLanes({{40.0F, {{0.0, 400.0}}}});
	const std::vector<Rml::Vertex> plain = fixture.draw();
	CHECK(count(plain, token("text")) > 0); // the text-color outline
	Rml::Element* root = document.QuerySelector(".event-display");
	REQUIRE(root != nullptr);
	root->SetClass("highlight-selected-borders", true);
	const std::vector<Rml::Vertex> light = fixture.draw();
	CHECK(count(light, token("text")) == 0);
	CHECK(count(light, token("danger")) > 0); // the danger color
}

TEST_CASE("a curve builds only the segments around the view", "[unit]")
{
	OneWindow fixture;
	fixture.show("curve { width: 400dp; height: 40dp; stroke-color: #0000ff; stroke-width: 2dp; }",
		R"(<curve id="curve" scale="10"/>)");
	auto& curve = fixture.element<ui::Curve>("curve");
	std::vector<ui::CurvePoint> points;
	points.reserve(10000);
	for (int i = 0; i < 10000; ++i)
		points.push_back({i * 100.0, (i % 2) * 1.0, engine::AutomationShape::Linear, 0.0});
	curve.setPoints(points);
	// 40 points per view: a quad per segment for three views.
	const size_t vertices = fixture.draw().size();
	CHECK(vertices > 0);
	CHECK(vertices <= 4 * 130);
}

TEST_CASE("a curve leaves its gaps empty: after a terminator, and in virgin territory outside its points", "[unit]")
{
	OneWindow fixture;
	fixture.show("curve { width: 400dp; height: 40dp; stroke-color: #0000ff; stroke-width: 2dp; }",
		R"(<curve id="curve" scale="10"/>)");
	auto& curve = fixture.element<ui::Curve>("curve");
	using engine::AutomationShape;
	// At 50, 150, 250 and 350 dp, the one at 150 a terminator, so that there is no line from it to the next.
	std::vector<ui::CurvePoint> points{{500.0, 0.5, AutomationShape::Linear, 0.0},
		{1500.0, 0.5, AutomationShape::Step, 0.0}, {2500.0, 0.5, AutomationShape::Linear, 0.0},
		{3500.0, 0.5, AutomationShape::Linear, 0.0}};
	points[1].terminator = true;
	// The lines drawn, from left to right, in the frame's pixels: a quad each, the line's width (2 dp) around its
	// ends. The frame reaches a view's width (400 dp) to the left of the view.
	const auto lines = [&fixture]()
	{
		std::vector<Rml::Vertex> vertices = fixture.draw();
		vertices.erase(std::remove_if(vertices.begin(), vertices.end(),
						   [](const Rml::Vertex& vertex) { return vertex.colour != blue(); }),
			vertices.end());
		std::vector<std::pair<float, float>> result;
		for (size_t i = 0; i + 4 <= vertices.size(); i += 4)
			result.emplace_back(std::min(vertices[i].position.x, vertices[i + 1].position.x) + 1.0F,
				std::max(vertices[i].position.x, vertices[i + 1].position.x) - 1.0F);
		return result;
	};
	using Lines = std::vector<std::pair<float, float>>;

	// With initial values the curve is level with its first point before it and with its last point after it.
	curve.setPoints(points);
	CHECK(lines() == Lines{{-1.0F, 450.0F}, {450.0F, 550.0F}, {650.0F, 750.0F}, {750.0F, 1201.0F}});
	// A terminator as the last point ends the curve there.
	points[3].terminator = true;
	curve.setPoints(points);
	CHECK(lines() == Lines{{-1.0F, 450.0F}, {450.0F, 550.0F}, {650.0F, 750.0F}});
	points[3].terminator = false;

	// A level of its own before the first point, as a trim curve's 0 dB: the curve jumps to the point there.
	curve.setLevelBefore(0.25);
	curve.setPoints(points);
	const Lines jumping = lines();
	REQUIRE(jumping.size() == 5); // the jump is one of them
	CHECK(jumping[0] == std::make_pair(-1.0F, 450.0F));
	CHECK(jumping[2] == std::make_pair(450.0F, 550.0F));
	curve.setPoints({});
	CHECK(lines() == Lines{{-1.0F, 1201.0F}}); // and a level line without points
	curve.setLevelBefore(std::nullopt);
	CHECK(lines().empty());

	// Virgin territory: no curve before the first point or after the last one.
	curve.setVirginTerritory(true);
	curve.setPoints(points);
	CHECK(lines() == Lines{{450.0F, 550.0F}, {650.0F, 750.0F}});
	// Scrolled so that the frame starts between the terminator and the next point (at 2000): no line comes from the
	// terminator.
	curve.SetAttribute("start", 6000);
	CHECK(lines() == Lines{{50.0F, 150.0F}});
}

TEST_CASE("a curve's Bezier handle is a square half way along its segment, on its line", "[unit]")
{
	OneWindow fixture;
	fixture.show("curve { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 2dp; }",
		R"(<curve id="curve" scale="10"/>)");
	auto& curve = fixture.element<ui::Curve>("curve");
	curve.setVirginTerritory(true); // nothing but the segment
	std::vector<ui::CurvePoint> points{
		{1000.0, 0.2, engine::AutomationShape::Linear, 0.0}, {3000.0, 0.8, engine::AutomationShape::Linear, 0.0}};
	for (const bool bend : {false, true})
	{
		if (bend)
			points[0] = {1000.0, 0.2, engine::AutomationShape::Curve, 0.8};
		curve.setPoints(points);
		curve.setBendHandle(std::nullopt);
		const std::vector<Rml::Vertex> line = fixture.draw();
		CHECK(count(line, red()) == 0);
		curve.setBendHandle(0);
		const std::vector<float> square = extent(fixture.draw(), red());
		CHECK(square[2] - square[0] == 7.0F);
		CHECK(square[3] - square[1] == 7.0F);
		const float middle = (square[0] + square[2]) / 2.0F;
		const std::vector<float> drawn = extent(line, blue());
		CHECK(middle == Approx((drawn[0] + drawn[2]) / 2.0F).margin(1.0F));
		// The line's height there: of its vertices nearest to the middle, or half way up a straight one.
		float height = (drawn[1] + drawn[3]) / 2.0F;
		if (bend)
		{
			float sum = 0.0F;
			int found = 0;
			for (const Rml::Vertex& vertex : line)
				if (vertex.colour == blue() && std::abs(vertex.position.x - middle) <= 2.0F)
				{
					sum += vertex.position.y;
					++found;
				}
			REQUIRE(found > 0);
			CHECK(std::abs((sum / static_cast<float>(found)) - height) > 10.0F); // well off the straight line
			height = sum / static_cast<float>(found);
		}
		CHECK((square[1] + square[3]) / 2.0F == Approx(height).margin(2.0F));
	}
}

TEST_CASE("a ruler's default scale counts in decimal steps of 1, 2 and 5", "[unit]")
{
	CHECK(ui::decimalStep(1.0) == std::pair<double, int>{1.0, 5});
	CHECK(ui::decimalStep(1.2) == std::pair<double, int>{2.0, 4});
	CHECK(ui::decimalStep(330.0) == std::pair<double, int>{500.0, 5});
	CHECK(ui::decimalStep(7000.0) == std::pair<double, int>{10000.0, 5});
	CHECK(ui::decimalStep(0.03).first == Catch::Approx(0.05));
	CHECK(ui::decimalLabel(1500.0, 500.0) == "1500");
	CHECK(ui::decimalLabel(-1000.0, 500.0) == "-1000");
	CHECK(ui::decimalLabel(0.30000000000000004, 0.1) == "0.3");
	CHECK(ui::decimalLabel(0.25, 0.05) == "0.25");
	CHECK(ui::decimalLabel(123456789.0, 10000.0) == "123456789");

	// Labelled marks at every step from the first at or after the start, minor ones between them.
	std::vector<ui::RulerMark> marks;
	ui::RulerScale().marks(-120.0, 401.0, 150.0, marks);
	REQUIRE(marks.size() == size_t{12}); // 3 labelled marks with 3 minor ones each
	CHECK(marks[0].position == 0.0);
	CHECK(marks[0].label == "0");
	CHECK(marks[1].position == 50.0);
	CHECK(marks[1].label.empty());
	CHECK(marks[8].label == "400");
}

TEST_CASE("a ruler labels the major ticks around the view, far enough apart for their labels", "[unit]")
{
	OneWindow fixture;
	ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
	fixture.show("ruler { width: 400dp; height: 20dp; font-family: Inter; font-size: 11dp; color: #ffffff; "
				 "stroke-color: #ffff00; stroke-width: 1dp; }",
		R"(<ruler id="ruler" scale="10" start="1000"/>)");
	auto& ruler = fixture.element<ui::Ruler>("ruler");
	double minimum = 0.0;
	std::set<double> labelled;
	ui::RulerScale scale;
	scale.marks = [&](double from, double to, double units, std::vector<ui::RulerMark>& marks)
	{
		minimum = units;
		ui::evenMarks(
			from, to, 1000.0, 4,
			[&labelled](double position)
			{
				labelled.insert(position);
				return "1";
			},
			marks);
	};
	ruler.setScale(scale);
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(minimum > 10.0 * 10.0); // labels are wider than 10 dp
	CHECK(minimum < 10.0 * 100.0);
	// The built range: one view either side of 1000 to 5000.
	const std::set<double> ticks{
		-3000.0, -2000.0, -1000.0, 0.0, 1000.0, 2000.0, 3000.0, 4000.0, 5000.0, 6000.0, 7000.0, 8000.0};
	CHECK(std::includes(labelled.begin(), labelled.end(), ticks.begin(), ticks.end()));
	// Ticks: a major and three minor ones per step.
	CHECK(count(vertices, Colour(255, 255, 0, 255)) == 4 * 4 * 12);
	CHECK(count(vertices, Colour(255, 255, 255, 255)) > 0); // the labels
}

TEST_CASE("a canvas with an end fits the stretch from its start to its end into its width", "[unit]")
{
	OneWindow fixture;
	Rml::ElementDocument& document = fixture.show(
		"ruler { width: 400dp; height: 20dp; }", R"(<ruler id="ruler" start="1000" end="5000" scale="3"/>)");
	auto& ruler = fixture.element<ui::Ruler>("ruler");
	std::pair<double, double> built;
	ui::RulerScale scale;
	scale.marks = [&built](double from, double to, double /*minimum*/, std::vector<ui::RulerMark>& /*marks*/)
	{ built = {from, to}; };
	ruler.setScale(scale);
	fixture.draw();
	// 10 units per dp, whatever the scale says: one view either side of 1000 to 5000.
	CHECK(built == std::pair<double, double>(-3000.0, 9000.0));
	// A narrower element shows the same stretch, at 20 units per dp: 10 would build from -1000 to 7000.
	ruler.SetProperty("width", "200dp");
	document.UpdateDocument();
	built = {};
	fixture.draw();
	CHECK(built == std::pair<double, double>(-3000.0, 9000.0));
}

TEST_CASE("a canvas that starts before 0 keeps its scale", "[unit]")
{
	OneWindow fixture;
	fixture.show("ruler { width: 400dp; height: 20dp; }", R"(<ruler id="ruler" start="-80" scale="10"/>)");
	std::pair<double, double> built;
	ui::RulerScale scale;
	scale.marks = [&built](double from, double to, double /*minimum*/, std::vector<ui::RulerMark>& /*marks*/)
	{ built = {from, to}; };
	fixture.element<ui::Ruler>("ruler").setScale(scale);
	fixture.draw();
	// 4000 units show, from -80 on, with one view either side.
	CHECK(built == std::pair<double, double>(-4080.0, 7920.0));
}

TEST_CASE("event lanes draw their bodies at body-opacity, their outlines as they are", "[unit]")
{
	// The event display's Event Opacity (reference manual p. 1604, #1313).
	OneWindow fixture;
	fixture.show(
		"event-lanes { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; stroke-width: 2dp; }",
		R"(<event-lanes id="lanes" scale="10"/>)");
	auto& lanes = fixture.element<ui::EventLanes>("lanes");
	ui::TimeSpan own{2000.0, 1000.0};
	own.color = 0x00ff00ffU;
	lanes.setLanes({{20.0F, {{1000.0, 500.0}, own}}});
	CHECK(count(fixture.draw(), red()) == 4);
	lanes.SetAttribute("body-opacity", 0.5);
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) == 0);
	CHECK(count(vertices, Colour{128, 0, 0, 128}) == 4);
	CHECK(count(vertices, Colour{0, 128, 0, 128}) == 4); // an own color too
	CHECK(count(vertices, blue()) == 16);                // the outlines stay
	lanes.SetAttribute("body-opacity", 0.0);
	vertices = fixture.draw();
	CHECK(count(vertices, Colour{0, 0, 0, 0}) == 0); // no bodies at all
	CHECK(count(vertices, blue()) == 16);
}

TEST_CASE("a waveform's brightness dims it or lightens it toward white", "[unit]")
{
	// The event display's Waveform Brightness (reference manual p. 1604, #1313): 0.5 as the style sheet draws it.
	CHECK(ui::brightened(green(), 0.5) == green());
	CHECK(ui::brightened(green(), 1.0) == Colour(255, 255, 255, 255));
	CHECK(ui::brightened(green(), 0.75) == Colour(128, 255, 128, 255));
	CHECK(ui::brightened(green(), 0.25) == Colour(0, 128, 0, 128));
	CHECK(ui::brightened(green(), 0.0) == Colour(0, 0, 0, 0));
	CHECK(ui::brightened(Colour(0, 100, 0, 100), 1.0) == Colour(100, 100, 100, 100)); // white at its own alpha

	OneWindow fixture;
	fixture.show("waveform { width: 4dp; height: 40dp; color: #00ff00; }", R"(<waveform id="wave" scale="100"/>)");
	auto& wave = fixture.element<ui::Waveform>("wave");
	ui::PeakColumns peaks;
	peaks.low = {-100, -100, -100, -100};
	peaks.high = {100, 100, 100, 100};
	wave.setPeaks({0.0, 400.0}, {peaks});
	CHECK(count(fixture.draw(), green()) == 4);
	wave.SetAttribute("brightness", 1.0);
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, green()) == 0);
	CHECK(count(vertices, Colour(255, 255, 255, 255)) == 4);
	wave.SetAttribute("brightness", 0.0);
	CHECK(fixture.draw().empty());
}

TEST_CASE("a multi-byte UTF-8 event name is cut between characters", "[unit]")
{
	// #1830: fitting cuts only between UTF-8 characters, not inside one.
	OneWindow fixture;
	ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
	fixture.show("event-names { width: 400dp; height: 100dp; font-family: Inter; font-size: 12dp; color: #ffffff; }",
		R"(<event-names id="names" scale="10"/>)");
	auto& names = fixture.element<ui::EventNames>("names");
	const Colour white{255, 255, 255, 255};
	const Rml::ComputedValues& computed = names.GetComputedValues();
	const Rml::FontFaceHandle font = names.GetFontFaceHandle();
	Rml::FontEngineInterface& fonts = *Rml::GetFontEngineInterface();
	const Rml::TextShapingContext shaping{
		computed.language(), computed.direction(), computed.font_kerning(), computed.letter_spacing()};
	const auto two = static_cast<float>(fonts.GetStringWidth(font, "ÄÖ", shaping));
	const auto three = static_cast<float>(fonts.GetStringWidth(font, "ÄÖÜ", shaping));
	REQUIRE(two > 0.0F);
	REQUIRE(three > two);
	// Room for two and a half characters: the third, two bytes long, must not be split or included.
	const float room = (two + three) / 2.0F;
	const float margin = std::round(computed.font_size() / 4.0F);
	names.setLanes({{40.0F, {{1000.0, (room + (2.0F * margin)) * 10.0F, "ÄÖÜ"}}}});
	const std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, white) == 2 * 4);
}

TEST_CASE("event names show at their events' top left, cut to fit or left out", "[unit]")
{
	// Show Event Names and Hide Truncated Event Names (reference manual pp. 1603-1604, #1313).
	OneWindow fixture;
	ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
	fixture.show("event-names { width: 400dp; height: 100dp; font-family: Inter; font-size: 12dp; color: #ffffff; "
				 "event-inset: 2dp; }",
		R"(<event-names id="names" scale="10"/>)");
	auto& names = fixture.element<ui::EventNames>("names");
	const Colour white{255, 255, 255, 255};
	// A name that fits its event: one glyph a quad, from a quarter em and the inset inside the event's top left. The
	// build starts a view left of and above the element.
	names.setLanes({{40.0F, {{1000.0, 1000.0, "Drums"}}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, white) == 5 * 4);
	std::vector<float> box = extent(vertices, white);
	CHECK(box[0] >= 400.0F + 100.0F + 3.0F);
	CHECK(box[0] <= 400.0F + 100.0F + 3.0F + 2.0F); // the D's own left side bearing
	CHECK(box[1] >= 100.0F + 2.0F);
	CHECK(box[2] < 400.0F + 200.0F);
	const float full = box[2] - box[0];

	// An event too short for it cuts it to the characters that fit; one too short for any shows none.
	names.setLanes({{40.0F, {{1000.0, full * 6.0, "Drums"}, {3000.0, 10.0, "Bass"}}}});
	vertices = fixture.draw();
	const size_t cut = count(vertices, white);
	CHECK(cut > 0);
	CHECK(cut < 5 * 4);
	CHECK(extent(vertices, white)[2] <= 400.0F + 100.0F + (full * 0.6F));
	// Hide Truncated Event Names leaves it out.
	names.SetAttribute("hide-truncated", true);
	CHECK(count(fixture.draw(), white) == 0);
	names.RemoveAttribute("hide-truncated");
	CHECK(count(fixture.draw(), white) == cut);

	// Of a thousand names, only those around the view are built: the view is 4000 units wide.
	std::vector<ui::EventNames::Name> many;
	many.reserve(1000);
	for (int i = 0; i < 1000; ++i)
		many.push_back({i * 1000.0, 900.0, "x"});
	names.setLanes({{40.0F, many}});
	vertices = fixture.draw();
	CHECK(count(vertices, white) >= 4 * 4);
	CHECK(count(vertices, white) <= 4 * 13);
}

TEST_CASE("part contents build only the parts, notes and controllers around the view", "[unit]")
{
	// Like the other canvas elements (#1313): the view is 4000 units wide, a build covers a view either side of it.
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	// A thousand parts with a note and a controller each.
	std::vector<ui::PartContents::Part> parts;
	parts.reserve(1000);
	for (int i = 0; i < 1000; ++i)
		parts.push_back({i * 1000.0, 900.0, {{i * 1000.0, 100.0, 60}}, {{i * 1000.0, 1.0}}, false, {}});
	contents.setLanes({{60.0F, parts}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) >= 4 * 4);
	CHECK(count(vertices, red()) <= 4 * 13);
	CHECK(count(vertices, blue()) <= 4 * 13);
	// One long part with ten thousand notes and controllers, a note every 100 units.
	ui::PartContents::Part part{0.0, 1000000.0, {}, {}, false, {}};
	part.notes.reserve(10000);
	part.controllers.reserve(10000);
	for (int i = 0; i < 10000; ++i)
	{
		part.notes.push_back({i * 100.0, 50.0, 60 + (i % 12)});
		part.controllers.push_back({i * 100.0, 0.5});
	}
	contents.setLanes({{60.0F, {part}}});
	vertices = fixture.draw();
	CHECK(count(vertices, red()) >= 4 * 40);
	CHECK(count(vertices, red()) <= 4 * 130);
	CHECK(count(vertices, blue()) >= 4 * 40);
	CHECK(count(vertices, blue()) <= 4 * 130);
}

TEST_CASE("part contents show notes as lines over the part's pitch range, controllers as bars", "[unit]")
{
	// Part Data Mode Lines, Show Controllers and Note Brightness (reference manual p. 1607, #1313).
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	ui::PartContents::Part part{
		1000.0, 2000.0, {{1000.0, 100.0, 64}, {1500.0, 100.0, 60}, {2000.0, 200.0, 62}}, {{1200.0, 0.5}}, false, {}};
	contents.setLanes({{60.0F, {part}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) == 3 * 4);
	// The build starts a view left of and above the element: the part's box is 500 to 700 by 100 to 160. Five pitches
	// share its 60 pixels: the highest at the top, the lowest at the bottom, 10 pixels each, a sixth of the box.
	std::vector<float> notes = extent(vertices, red());
	CHECK(notes == std::vector<float>{500.0F, 100.0F, 620.0F, 160.0F});
	// The controller at half its value: a quarter of the box's height, from its bottom.
	CHECK(extent(vertices, blue()) == std::vector<float>{520.0F, 152.0F, 521.0F, 160.0F});

	// Note Brightness lightens them toward white.
	contents.SetAttribute("brightness", 1.0);
	vertices = fixture.draw();
	CHECK(count(vertices, red()) == 0);
	CHECK(count(vertices, Colour(255, 255, 255, 255)) == 3 * 4);

	// One pitch: its line in the middle of the box, at most a sixth of it high.
	contents.setLanes({{60.0F, {{1000.0, 2000.0, {{1000.0, 100.0, 60}}, {}, false, {}}}}});
	notes = extent(fixture.draw(), Colour(255, 255, 255, 255));
	CHECK(notes[1] == 125.0F);
	CHECK(notes[3] == 135.0F);
	// A controller at the part's end ends there too.
	contents.setLanes({{60.0F, {{1000.0, 2000.0, {}, {{2995.0, 1.0}}, false, {}}}}});
	CHECK(extent(fixture.draw(), blue()) == std::vector<float>{699.0F, 145.0F, 700.0F, 160.0F});
	// Notes outside the part's box don't show past it.
	contents.setLanes({{60.0F, {{1000.0, 500.0, {{1400.0, 1000.0, 60}}, {}, false, {}}}}});
	notes = extent(fixture.draw(), Colour(255, 255, 255, 255));
	CHECK(notes[0] == 540.0F);
	CHECK(notes[2] == 550.0F);
}

TEST_CASE("part contents show a part's notes as notation in Scores mode", "[unit]")
{
	// Part Data Mode Scores (reference manual p. 1607, #1313): notes as noteheads with stems on a five-line staff,
	// with ledger lines past it, and controllers as bars as in Lines mode.
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	ui::PartContents::Part part{1000.0, 2000.0,
		{{1000.0, 100.0, 64, 0, g_quarter}, {1500.0, 100.0, 67, g_quarter, g_quarter},
			{2000.0, 200.0, 71, 2 * g_quarter, g_quarter}},
		{{1500.0, 0.5}}, false, {}};
	part.scores = true;
	contents.setLanes({{100.0F, {part}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	// Three filled noteheads of 12 vertices and three stems of 4, in red; the staff and clef in blue.
	CHECK(count(vertices, red()) == (3 * 12) + (3 * 4));
	const auto corner = [&vertices](float x, float y, Colour colour)
	{
		return std::any_of(vertices.begin(), vertices.end(),
			[&](const Rml::Vertex& v) { return v.colour == colour && v.position.x == x && v.position.y == y; });
	};
	// Treble clef, the staff from 110 to 190; the part spans 500 to 700, its first note clear of the clef. E4 and G4
	// sit on the bottom line and in the space above it, B4 on the middle line.
	CHECK(corner(500.0F, 110.0F, blue())); // the top staff line's left end
	CHECK(corner(700.0F, 110.0F, blue())); // and right end
	CHECK(corner(500.0F, 190.0F, blue())); // the bottom staff line's left end
	CHECK(corner(530.0F, 190.0F, red()));  // the E4 notehead's left edge
	CHECK(corner(539.0F, 170.0F, red()));  // the G4 notehead's left edge
	CHECK(corner(589.0F, 150.0F, red()));  // the B4 notehead's left edge
	// The controller at half its value: a quarter of the box's height, from its bottom, blue.
	CHECK(corner(550.0F, 187.0F, blue()));
	CHECK(corner(550.0F, 200.0F, blue()));

	// Two pitches two octaves apart: each note gets ledger lines past the staff's edges.
	ui::PartContents::Part wide{
		1000.0, 2000.0, {{1000.0, 100.0, 60, 0, g_quarter}, {2000.0, 100.0, 84, g_quarter, g_quarter}}, {}, false, {}};
	wide.scores = true;
	contents.setLanes({{100.0F, {wide}}});
	vertices = fixture.draw();
	CHECK(count(vertices, red()) == (2 * 12) + (2 * 4));
	// The staff from 130 to 170, and a ledger line above and below, with the lower one inside the part.
	CHECK(corner(512.0F, 180.0F, blue()));
	CHECK(corner(591.0F, 120.0F, blue()));
}

TEST_CASE("part contents draw note values, flags and beams in Scores mode", "[unit]")
{
	// #2782: whole and half notes have hollow noteheads, whole notes no stem, shorter notes flags or beams from their
	// lengths and the part's time signature, with the tempo-map ticks the event display gives them.
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	const auto drawPart = [&](std::vector<ui::PartContents::Note> notes, int beats = 4, int beatType = 4)
	{
		ui::PartContents::Part part{1000.0, 2000.0, std::move(notes), {}, false, {}};
		part.scores = true;
		part.beats = beats;
		part.beatType = beatType;
		contents.setLanes({{100.0F, {part}}});
		return fixture.draw();
	};
	const auto corner = [](const std::vector<Rml::Vertex>& vertices, float x, float y, Colour colour)
	{
		return std::any_of(vertices.begin(), vertices.end(),
			[&](const Rml::Vertex& v) { return v.colour == colour && v.position.x == x && v.position.y == y; });
	};

	// A whole note: a hollow ring of 48 vertices, no stem.
	std::vector<Rml::Vertex> vertices = drawPart({{1000.0, 100.0, 71, 0, 4 * g_quarter}});
	CHECK(count(vertices, red()) == 48);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 142.0F, 552.0F, 158.0F});

	// A half note: the ring and a stem.
	vertices = drawPart({{1000.0, 100.0, 71, 0, 2 * g_quarter}});
	CHECK(count(vertices, red()) == 48 + 4);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 110.0F, 552.0F, 158.0F});

	// A quarter note: a filled ellipse and a stem.
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter}});
	CHECK(count(vertices, red()) == 12 + 4);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 110.0F, 552.0F, 158.0F});

	// An eighth note alone in its beat: filled head, stem and one flag.
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 2}});
	CHECK(count(vertices, red()) == 12 + 4 + 4);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 110.0F, 561.0F, 158.0F});

	// Two eighths in one beat are beamed: stems and one beam, no flags.
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 2}, {1800.0, 100.0, 71, g_quarter / 2, g_quarter / 2}});
	CHECK(count(vertices, red()) == (2 * (12 + 4)) + 4);
	CHECK(corner(vertices, 549.0F, 110.0F, red())); // the beam's upper left corner

	// Two eighths in different beats of 4/4 have flags; in 6/8, three eighths share a beat, so they beam.
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 2}, {1800.0, 100.0, 71, g_quarter, g_quarter / 2}});
	CHECK(count(vertices, red()) == 2 * (12 + 4 + 4));
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 2}, {1800.0, 100.0, 71, g_quarter, g_quarter / 2}}, 6, 8);
	CHECK(count(vertices, red()) == (2 * (12 + 4)) + 4);

	// A sixteenth note has two flags; two in one beat share two beams.
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 4}});
	CHECK(count(vertices, red()) == 12 + 4 + (2 * 4));
	vertices = drawPart({{1000.0, 100.0, 71, 0, g_quarter / 4}, {1800.0, 100.0, 71, g_quarter / 4, g_quarter / 4}});
	CHECK(count(vertices, red()) == (2 * (12 + 4)) + (2 * 4));
}

TEST_CASE("part contents draw a drum map's score settings in Scores mode", "[unit]")
{
	// #1838 (reference manual p. 1237): display notes, noteheads, voices and techniques on a percussion staff, without
	// the sounds that have no instrument type.
	using Contents = ui::PartContents;
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<Contents>("contents");
	const auto drawPart = [&](std::vector<Contents::Note> notes, const Contents::DrumNotation& kick,
							  const Contents::DrumNotation& hat = {})
	{
		Contents::Part part{1000.0, 2000.0, std::move(notes), {}, false, {}};
		part.scores = true;
		std::vector<Contents::DrumNotation> notation(128);
		notation.at(36) = kick;
		notation.at(42) = hat;
		part.percussion = std::make_shared<const std::vector<Contents::DrumNotation>>(std::move(notation));
		contents.setLanes({{100.0F, {part}}});
		return fixture.draw();
	};
	const std::vector<Contents::Note> quarter = {{1000.0, 100.0, 36, 0, g_quarter}};
	using Head = Contents::Notehead;
	using Mark = Contents::TechniqueMark;

	// The percussion clef's two bars of 4 vertices and the five staff lines, on the middle line.
	const std::vector<Rml::Vertex> vertices = drawPart(quarter, {true, 71, Head::Default, 0, Mark::None});
	CHECK(count(vertices, blue()) == (2 + 5) * 4);
	// Pitch 36 at its display note, B4: on the middle line, the stem up in the voice Stem Up 1.
	CHECK(count(vertices, red()) == 12 + 4);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 110.0F, 552.0F, 158.0F});
	// Down in Stem Down 1; and the display note's place: G4, two lines lower.
	CHECK(extent(drawPart(quarter, {true, 71, Head::Default, 1, Mark::None}), red()) ==
		std::vector<float>{530.0F, 142.0F, 552.0F, 190.0F});
	CHECK(extent(drawPart(quarter, {true, 67, Head::Default, 0, Mark::None}), red()) ==
		std::vector<float>{530.0F, 130.0F, 552.0F, 178.0F});
	// A display note off the staff's white keys has no accidental.
	CHECK(count(drawPart(quarter, {true, 66, Head::Default, 0, Mark::None}), red()) == 12 + 4);
	// Without an instrument type nothing but the staff shows.
	CHECK(count(drawPart(quarter, {false, 71, Head::Default, 0, Mark::None}), red()) == 0);

	// Each notehead set's vertices for a quarter note, with the stem's 4, and for a whole note, hollow or ringed.
	struct Shape
	{
		Head head;
		size_t quarter;
		size_t whole;
	};
	for (const Shape& shape : {Shape{Head::Default, 12, 48}, {Head::Circled, 48 + 12, 48}, {Head::X, 8, 48 + 8},
			 {Head::CircleX, 48 + 8, 48 + 8}, {Head::Plus, 8, 48 + 8}, {Head::Diamond, 4, 16},
			 {Head::TriangleUp, 3, 12}, {Head::TriangleDown, 3, 12}, {Head::TriangleLeft, 3, 12},
			 {Head::TriangleRight, 3, 12}, {Head::Slash, 4, 16}, {Head::Rectangular, 4, 16}})
	{
		INFO("notehead " << static_cast<int>(shape.head));
		const Contents::DrumNotation kick{true, 71, shape.head, 0, Mark::None};
		CHECK(count(drawPart(quarter, kick), red()) == shape.quarter + 4);
		CHECK(count(drawPart({{1000.0, 100.0, 36, 0, 4 * g_quarter}}, kick), red()) == shape.whole);
	}

	// The techniques' marks: a ring, a ring with a line, a plus.
	CHECK(count(drawPart(quarter, {true, 71, Head::Default, 0, Mark::Open}), red()) == 12 + 4 + 48);
	CHECK(count(drawPart(quarter, {true, 71, Head::Default, 0, Mark::HalfOpen}), red()) == 12 + 4 + 48 + 4);
	CHECK(count(drawPart(quarter, {true, 71, Head::Default, 0, Mark::Closed}), red()) == 12 + 4 + 8);

	// Two eighths in a beat share a beam in one voice; in two voices each has its own stem and flag.
	const std::vector<Contents::Note> eighths = {
		{1000.0, 100.0, 36, 0, g_quarter / 2}, {1800.0, 100.0, 42, g_quarter / 2, g_quarter / 2}};
	const Contents::DrumNotation kick{true, 65, Head::Default, 0, Mark::None};
	CHECK(count(drawPart(eighths, kick, {true, 79, Head::Default, 0, Mark::None}), red()) == (2 * (12 + 4)) + 4);
	CHECK(count(drawPart(eighths, kick, {true, 79, Head::Default, 1, Mark::None}), red()) == 2 * (12 + 4 + 4));
}

TEST_CASE("root keys map to the major key with fewer accidentals", "[unit]")
{
	// #2782: sharp-spelled black-key roots take the enharmonic major key with fewer accidentals, so a common key
	// such as "D#" doesn't spell its plain notes with double accidentals.
	CHECK(ui::keySignatureForRoot("C") == 0);
	CHECK(ui::keySignatureForRoot("G") == 1);
	CHECK(ui::keySignatureForRoot("D") == 2);
	CHECK(ui::keySignatureForRoot("A") == 3);
	CHECK(ui::keySignatureForRoot("E") == 4);
	CHECK(ui::keySignatureForRoot("B") == 5);
	CHECK(ui::keySignatureForRoot("F#") == 6);
	CHECK(ui::keySignatureForRoot("F") == -1);
	CHECK(ui::keySignatureForRoot("C#") == -5);
	CHECK(ui::keySignatureForRoot("D#") == -3);
	CHECK(ui::keySignatureForRoot("G#") == -4);
	CHECK(ui::keySignatureForRoot("A#") == -2);
	CHECK(ui::keySignatureForRoot("") == 0);
	CHECK(ui::keySignatureForRoot("H") == 0);
}

TEST_CASE("part contents spell notes by key and draw accidentals in Scores mode", "[unit]")
{
	// #2782: notes are spelled by the major key, with sharps or flats in the key's direction and double accidentals
	// where the key gives them; their accidental shows before the notehead.
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	const auto drawPart = [&](int keySignature, int pitch)
	{
		ui::PartContents::Part part{1000.0, 2000.0, {{1000.0, 100.0, pitch, 0, 4 * g_quarter}}, {}, false, {}};
		part.scores = true;
		part.keySignature = keySignature;
		contents.setLanes({{100.0F, {part}}});
		return fixture.draw();
	};

	// C major: pitch 73 is C sharp, on the C line at 140, with a sharp sign (16 vertices).
	std::vector<Rml::Vertex> vertices = drawPart(0, 73);
	CHECK(count(vertices, red()) == 48 + 16);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 129.0F, 564.0F, 151.0F});
	// F major: the same pitch is D flat, one diatonic step higher at 130, with a flat sign.
	vertices = drawPart(-1, 73);
	CHECK(count(vertices, red()) == 48 + 16);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 119.0F, 564.0F, 141.0F});
	// F major's B is flat: B flat at 150 has a flat sign, B natural at 150 none.
	vertices = drawPart(-1, 70);
	CHECK(count(vertices, red()) == 48 + 16);
	vertices = drawPart(-1, 71);
	CHECK(count(vertices, red()) == 48);
	// G sharp major has F double sharp in its scale: pitch 67 is spelled F double sharp, 32 vertices of accidentals.
	vertices = drawPart(8, 67);
	CHECK(count(vertices, red()) == 48 + 32);
	CHECK(extent(vertices, red()) == std::vector<float>{530.0F, 169.0F, 574.0F, 191.0F});
	// A key with a double flat in its scale, pitch 69 as B double flat: 32 vertices of accidentals.
	vertices = drawPart(-8, 69);
	CHECK(count(vertices, red()) == 48 + 32);
}

TEST_CASE("part contents choose treble and bass clefs from the part's range in Scores mode", "[unit]")
{
	// #2782: a part's clef comes from its range; the staff and notes sit at that clef's pitches.
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	const auto corner = [](const std::vector<Rml::Vertex>& vertices, float x, float y, Colour colour)
	{
		return std::any_of(vertices.begin(), vertices.end(),
			[&](const Rml::Vertex& v) { return v.colour == colour && v.position.x == x && v.position.y == y; });
	};

	// A high part (B4 to E5) takes treble clef, its staff from 110 to 190 and B4 on its middle line at 150.
	ui::PartContents::Part high{
		1000.0, 2000.0, {{1000.0, 100.0, 71, 0, g_quarter}, {2000.0, 100.0, 76, g_quarter, g_quarter}}, {}, false, {}};
	high.scores = true;
	contents.setLanes({{100.0F, {high}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(corner(vertices, 500.0F, 110.0F, blue())); // the top staff line's left end
	CHECK(corner(vertices, 700.0F, 110.0F, blue()));
	CHECK(corner(vertices, 500.0F, 190.0F, blue())); // the bottom staff line's left end
	CHECK(corner(vertices, 530.0F, 150.0F, red()));  // B4's notehead left edge, on the middle line
	CHECK(corner(vertices, 589.0F, 120.0F, red()));  // E5's notehead left edge, in the space below the top line

	// A low part (C2 to C3) takes bass clef, its staff from 130 to 170 and C3 at 155, with ledger lines below.
	ui::PartContents::Part low{
		1000.0, 2000.0, {{1000.0, 100.0, 48, 0, g_quarter}, {2000.0, 100.0, 36, g_quarter, g_quarter}}, {}, false, {}};
	low.scores = true;
	contents.setLanes({{100.0F, {low}}});
	vertices = fixture.draw();
	CHECK(corner(vertices, 500.0F, 130.0F, blue())); // the top staff line's left end
	CHECK(corner(vertices, 700.0F, 130.0F, blue()));
	CHECK(corner(vertices, 500.0F, 170.0F, blue())); // the bottom staff line's left end
	CHECK(corner(vertices, 515.0F, 155.0F, red()));  // C3's notehead left edge
	CHECK(corner(vertices, 591.0F, 180.0F, blue())); // C2's upper ledger line
	CHECK(corner(vertices, 591.0F, 190.0F, blue())); // its lower ledger line
}

TEST_CASE("part contents show a drum part's notes as diamonds and controllers at their brightness", "[unit]")
{
	// Drum note symbols on tracks with a drum map (reference manual pp. 1603, 1607) and Controller Brightness (#1313).
	OneWindow fixture;
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; stroke-color: #0000ff; "
				 "stroke-width: 1dp; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	ui::PartContents::Part part{
		1000.0, 2000.0, {{1000.0, 100.0, 64}, {1500.0, 100.0, 60}, {2000.0, 200.0, 62}}, {{1200.0, 0.5}}, true, {}};
	contents.setLanes({{60.0F, {part}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	// Each note a diamond as high as its line would be, centred on its start but inside the part: the first one
	// starts at the part's start, 500 to 510 by 100 to 110, its corners in the middle of its sides.
	CHECK(count(vertices, red()) == 3 * 4);
	CHECK(extent(vertices, red()) == std::vector<float>{500.0F, 100.0F, 605.0F, 160.0F});
	const auto corner = [&vertices](float x, float y)
	{
		return std::any_of(vertices.begin(), vertices.end(),
			[&](const Rml::Vertex& v) { return v.colour == red() && v.position.x == x && v.position.y == y; });
	};
	CHECK(corner(505.0F, 100.0F));
	CHECK(corner(510.0F, 105.0F));
	CHECK(corner(505.0F, 110.0F));
	CHECK(corner(500.0F, 105.0F));
	CHECK(corner(545.0F, 155.0F)); // the second, centred on its start at 550
	CHECK(!corner(500.0F, 100.0F));

	// Controller Brightness lightens the bars toward white, as Note Brightness does the notes.
	CHECK(count(vertices, blue()) == 4);
	contents.SetAttribute("controller-brightness", 1.0);
	vertices = fixture.draw();
	CHECK(count(vertices, blue()) == 0);
	CHECK(count(vertices, Colour(255, 255, 255, 255)) == 4);
	CHECK(count(vertices, red()) == 3 * 4);
}

TEST_CASE("part contents keep a drum part's diamonds inside its box, at least 4 dp high", "[unit]")
{
	// At a monitor scale of 2 a dp is two pixels: the view is 800 pixels wide, 5 units each, and the build starts a
	// view left of and above the element, so a 20 dp lane at the top is 200 to 240.
	OneWindow fixture(2.0F);
	fixture.show("part-contents { width: 400dp; height: 100dp; color: #ff0000; }",
		R"(<part-contents id="contents" scale="10"/>)");
	auto& contents = fixture.element<ui::PartContents>("contents");
	// Two dozen pitches share the 40 pixels, a line of 2 each, yet each diamond is 4 dp, 8 pixels, high: the top and
	// bottom rows' diamonds stay inside the box, the first one inside the part, which starts at 1000.
	ui::PartContents::Part part{1000.0, 2000.0, {}, {}, true, {}};
	for (int pitch = 36; pitch < 60; ++pitch)
		part.notes.push_back({1000.0 + ((pitch - 36) * 50.0), 50.0, pitch});
	contents.setLanes({{20.0F, {part}}});
	std::vector<Rml::Vertex> vertices = fixture.draw();
	CHECK(count(vertices, red()) == 24 * 4);
	CHECK(extent(vertices, red()) == std::vector<float>{1000.0F, 200.0F, 1234.0F, 240.0F});
	// Pitch 48 at 1600 units, x 1120, in the row at 218 to 220: its corners on whole pixels, 4 either side.
	const auto corner = [&vertices](float x, float y)
	{
		return std::any_of(vertices.begin(), vertices.end(),
			[&](const Rml::Vertex& v) { return v.colour == red() && v.position.x == x && v.position.y == y; });
	};
	CHECK(corner(1120.0F, 215.0F));
	CHECK(corner(1124.0F, 219.0F));
	CHECK(corner(1120.0F, 223.0F));
	CHECK(corner(1116.0F, 219.0F));

	// A part 4 pixels wide: its diamond no wider than the part, inside it.
	contents.setLanes({{20.0F, {{4000.0, 20.0, {{4000.0, 10.0, 60}}, {}, true, {}}}}});
	vertices = fixture.draw();
	CHECK(count(vertices, red()) == 4);
	const std::vector<float> narrow = extent(vertices, red());
	CHECK(narrow[0] == 1600.0F);
	CHECK(narrow[2] == 1604.0F);
	CHECK(narrow[1] >= 200.0F);
	CHECK(narrow[3] <= 240.0F);
}
