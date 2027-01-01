// SPDX-License-Identifier: GPL-3.0-or-later
// Color handling (#94, docs/features/colors.md): events and parts with colors of their own or their track's, the
// project's color set, and colors for new tracks (editing.autoTrackColor); in the app's project window the track
// list's and the event display's colors, the color menu and the project colors setup dialog.
#include "uiapp.h"

#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/moviefiles.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/pseudolocale.h"
#include "ui/shell.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Property.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase;
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId addTrack(Client& client, Json parameters)
	{
		return run(client, "track.add", std::move(parameters)).at("track").at("id").get<ObjectId>();
	}

	Json withId(const Json& list, ObjectId id)
	{
		const auto found = std::find_if(
			list.begin(), list.end(), [id](const Json& object) { return object.at("id").get<ObjectId>() == id; });
		REQUIRE(found != list.end());
		return *found;
	}

	Json colorOf(Client& client, const char* list, ObjectId id)
	{
		return withId(run(client, "project.get").at(list), id).at("color");
	}

	ObjectId addClip(Client& client)
	{
		const ObjectId media = run(client, "media.add",
			{{"path", "/audio/loop.wav"}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 192000}})
								   .at("media")
								   .at("id")
								   .get<ObjectId>();
		return run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	}

	// The last event of that name the client received, or null.
	Json lastEvent(Client& client, const std::string& name)
	{
		Json found;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == name)
				found = event->data;
		return found;
	}
}

TEST_CASE("audio events and MIDI parts have a color of their own, or their track's", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = addTrack(client, {{"type", "audio"}, {"color", "#204060"}});
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	const ObjectId clip = addClip(client);
	const ObjectId event = run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 0}})
							   .at("event")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId part = run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", 3840}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();

	// By default they follow their track (reference manual p. 114): no color of their own.
	CHECK(colorOf(client, "audioEvents", event).is_null());
	CHECK(colorOf(client, "midiParts", part).is_null());

	// event.set colors both, also locked ones, and announces them.
	run(client, "event.set", {{"events", {part}}, {"lock", true}});
	run(client, "event.set", {{"events", {event, part}}, {"color", "#a0c0e0"}});
	CHECK(colorOf(client, "audioEvents", event) == "#a0c0e0");
	CHECK(colorOf(client, "midiParts", part) == "#a0c0e0");
	CHECK(lastEvent(client, "midiPart.changed").at("part").at("color") == "#a0c0e0");
	// event.get tells the info line their own color (#1316), null while they follow their track.
	const auto infoColor = [&client](ObjectId id)
	{ return run(client, "event.get", {{"events", {id}}}).at("events").at(0).at("color"); };
	CHECK(infoColor(event) == "#a0c0e0");
	CHECK(infoColor(part) == "#a0c0e0");
	// A track's new color leaves them theirs.
	run(client, "track.set", {{"track", audio}, {"color", "#ffffff"}});
	CHECK(colorOf(client, "audioEvents", event) == "#a0c0e0");

	// Pieces of a split event keep its color.
	const Json pieces = run(client, "event.split", {{"events", {event}}, {"positions", {24000}}}).at("events");
	REQUIRE(pieces.size() == 1);
	CHECK(colorOf(client, "audioEvents", pieces[0].get<ObjectId>()) == "#a0c0e0");

	// Null: back to the track's color (p. 115). Undo puts the color back.
	run(client, "event.set", {{"events", {part}}, {"color", nullptr}});
	CHECK(colorOf(client, "midiParts", part).is_null());
	CHECK(infoColor(part).is_null());
	run(client, "history.undo");
	CHECK(colorOf(client, "midiParts", part) == "#a0c0e0");

	CHECK_THAT(reject(client, "event.set", {{"events", {part}}, {"color", "red"}}), ContainsSubstring("#rrggbb"));
	CHECK_THAT(reject(client, "event.set", {{"events", {part}}, {"color", "#12345g"}}), ContainsSubstring("#rrggbb"));
	CHECK_THAT(reject(client, "event.set", {{"events", {part}}, {"color", ""}}), ContainsSubstring("#rrggbb"));
}

TEST_CASE("a project has a color set that project.set changes, with undo", "[unit]")
{
	Engine engine;
	Client client(engine);

	// New projects have the factory colors, each with a name.
	const Json factory = run(client, "project.get").at("colors");
	REQUIRE(factory.size() == 16);
	std::set<std::string> distinct;
	for (const Json& color : factory)
	{
		CHECK_FALSE(color.at("name").get<std::string>().empty());
		distinct.insert(color.at("color").get<std::string>());
	}
	CHECK(distinct.size() == factory.size());

	const Json colors = {{{"name", "Drums"}, {"color", "#ff0000"}}, {{"name", "Bass"}, {"color", "#00ff00"}}};
	run(client, "project.set", {{"colors", colors}});
	CHECK(run(client, "project.get").at("colors") == colors);
	CHECK(lastEvent(client, "project.changed").at("colors") == colors);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Change project");

	run(client, "history.undo");
	CHECK(run(client, "project.get").at("colors") == factory);
	CHECK(lastEvent(client, "project.changed").at("colors") == factory);
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("colors") == colors);

	CHECK_THAT(reject(client, "project.set", {{"colors", Json::array()}}), ContainsSubstring("at least one"));
	CHECK_THAT(reject(client, "project.set", {{"colors", {{{"name", "X"}, {"color", "#fff"}}}}}),
		ContainsSubstring("#rrggbb"));
	CHECK(run(client, "project.get").at("colors") == colors);
}

TEST_CASE("editing.defaultColors is the color set of new projects", "[unit]")
{
	// Save Color Set as Default in the project colors setup's Options tab (reference manual p. 118).
	Engine engine;
	Client client(engine);
	const Json factory = run(client, "project.factoryColors").at("colors");
	CHECK(run(client, "settings.get", {{"key", "editing.defaultColors"}}).at("value") == Json::array());

	const Json colors = {{{"name", "Drums"}, {"color", "#ff0000"}}, {{"name", "Bass"}, {"color", "#00ff00"}}};
	run(client, "settings.set", {{"key", "editing.defaultColors"}, {"value", colors}});
	CHECK(run(client, "project.get").at("colors") == factory); // the open project keeps its set
	run(client, "project.new");
	CHECK(run(client, "project.get").at("colors") == colors);

	CHECK_THAT(reject(client, "settings.set",
				   {{"key", "editing.defaultColors"}, {"value", {{{"name", "X"}, {"color", "#fff"}}}}}),
		ContainsSubstring("editing.defaultColors"));

	// An empty set is the factory set again.
	run(client, "settings.set", {{"key", "editing.defaultColors"}, {"value", Json::array()}});
	run(client, "project.new");
	CHECK(run(client, "project.get").at("colors") == factory);
}

TEST_CASE("a template keeps its own color set over editing.defaultColors", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json own = {{{"name", "Strings"}, {"color", "#123456"}}};
	run(client, "project.set", {{"colors", own}});
	run(client, "project.saveTemplate", {{"name", "Orchestra"}});

	const Json colors = {{{"name", "Drums"}, {"color", "#ff0000"}}, {{"name", "Bass"}, {"color", "#00ff00"}}};
	run(client, "settings.set", {{"key", "editing.defaultColors"}, {"value", colors}});
	run(client, "project.new", {{"template", "Orchestra"}});
	CHECK(run(client, "project.get").at("colors") == own);
	run(client, "project.new");
	CHECK(run(client, "project.get").at("colors") == colors);
}

TEST_CASE("the project an engine starts with has the default color set and Default bus presets", "[integration]")
{
	// The start screen's Close, headless runs and MCP clients stay in it, so it gets what project.new gives (#2119).
	const test::TempDir dir;
	const Json colors = {{{"name", "Drums"}, {"color", "#ff0000"}}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "settings.set", {{"key", "editing.defaultColors"}, {"value", colors}});
		run(client, "bus.add", {{"direction", "output"}, {"name", "Monitor"}, {"format", "stereo"}});
		run(client, "bus.savePreset", {{"direction", "output"}, {"name", "Default"}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json project = run(client, "project.get");
	CHECK(project.at("colors") == colors);
	std::vector<std::string> outputs;
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "output")
			outputs.push_back(bus.at("name").get<std::string>());
	CHECK(outputs == std::vector<std::string>{"Stereo Out", "Monitor"});
	CHECK(run(client, "history.get").at("steps").empty());
}

TEST_CASE("a Default bus preset alone gives the project an engine starts with its busses", "[integration]")
{
	// No default color set: the Default preset alone queues the project.new (#2119), and the colors stay the factory
	// set.
	const test::TempDir dir;
	Json factory;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		factory = run(client, "project.factoryColors").at("colors");
		run(client, "bus.add", {{"direction", "input"}, {"name", "Mic"}, {"format", "mono"}});
		run(client, "bus.savePreset", {{"direction", "input"}, {"name", "Default"}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json project = run(client, "project.get");
	CHECK(project.at("colors") == factory);
	std::vector<std::string> inputs;
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "input")
			inputs.push_back(bus.at("name").get<std::string>());
	CHECK(inputs == std::vector<std::string>{"Stereo In", "Mic"});
	CHECK(run(client, "history.get").at("steps").empty());
}

TEST_CASE("editing.autoTrackColor colors new tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json colors = {{{"name", "A"}, {"color", "#aa0000"}}, {{"name", "B"}, {"color", "#00bb00"}},
		{{"name", "C"}, {"color", "#0000cc"}}};
	run(client, "project.set", {{"colors", colors}});
	const auto mode = [&client](const char* value)
	{ run(client, "settings.set", {{"key", "editing.autoTrackColor"}, {"value", value}}); };
	const auto added = [&client](Json parameters)
	{ return colorOf(client, "tracks", addTrack(client, std::move(parameters))); };

	// The default (reference manual p. 1621): the track's default color.
	CHECK(added({{"type", "audio"}}).is_null());

	// The previous track's color: the one above the new track in the list.
	mode("previous");
	const ObjectId first = addTrack(client, {{"type", "audio"}, {"color", "#00bb00"}, {"index", 0}});
	CHECK(added({{"type", "audio"}, {"index", 1}}) == "#00bb00");
	CHECK(added({{"type", "audio"}, {"index", 0}}).is_null()); // none above it
	// A given color wins.
	CHECK(added({{"type", "audio"}, {"index", 1}, {"color", "#123456"}}) == "#123456");

	// The next color of the set after the previous track's, around at the end; the first after one that isn't in it.
	mode("previousPlusOne");
	run(client, "track.move", {{"track", first}, {"parent", 0}, {"index", 0}});
	CHECK(added({{"type", "midi"}, {"index", 1}}) == "#0000cc");
	CHECK(added({{"type", "midi"}, {"index", 2}}) == "#aa0000");
	run(client, "track.set", {{"track", first}, {"color", "#ffffff"}});
	CHECK(added({{"type", "midi"}, {"index", 1}}) == "#aa0000");

	// The color last applied to an event or part; the default before any.
	mode("lastApplied");
	CHECK(added({{"type", "audio"}}).is_null());
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	const ObjectId part = run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", 960}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	run(client, "event.set", {{"events", {part}}, {"color", "#0000cc"}});
	run(client, "event.set", {{"events", {part}}, {"color", nullptr}}); // not a color applied
	CHECK(added({{"type", "audio"}}) == "#0000cc");
	// It's the color the user last applied, also in the next project.
	run(client, "project.new");
	CHECK(added({{"type", "audio"}}) == "#0000cc");
	run(client, "project.set", {{"colors", colors}});

	// A random color of the set.
	mode("random");
	for (int i = 0; i < 10; ++i)
	{
		const Json color = added({{"type", "audio"}});
		CHECK(std::any_of(colors.begin(), colors.end(), [&color](const Json& c) { return c.at("color") == color; }));
	}

	// With editing.applyFolderColor a folder's color wins inside it.
	run(client, "settings.set", {{"key", "editing.applyFolderColor"}, {"value", true}});
	const ObjectId folder = addTrack(client, {{"type", "folder"}, {"color", "#334455"}});
	CHECK(added({{"type", "audio"}, {"parent", folder}}) == "#334455");
}

TEST_CASE("MIDI functions keep their parts' colors and give the tracks they add the color for new tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	run(client, "project.set",
		{{"colors", {{{"name", "A"}, {"color", "#aa0000"}}, {{"name", "B"}, {"color", "#00bb00"}}}}});
	run(client, "settings.set", {{"key", "editing.autoTrackColor"}, {"value", "previousPlusOne"}});
	const ObjectId track = addTrack(client, {{"type", "midi"}, {"color", "#aa0000"}});
	const auto addPart = [&client, track](int position, const char* color)
	{
		const auto part = run(client, "midiPart.add", {{"track", track}, {"position", position}, {"length", 960}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
		run(client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", 10}, {"pitch", 60}, {"velocity", 0.5}},
						{{"position", 10}, {"length", 10}, {"pitch", 62}, {"velocity", 0.5}}}}});
		run(client, "event.set", {{"events", {part}}, {"color", color}});
		return part;
	};

	// Dissolve Part: the new parts keep the part's color, the new tracks after it get the next colors of the set.
	const Json dissolved =
		run(client, "midi.dissolve", {{"parts", {addPart(0, "#123456")}}, {"by", "pitch"}, {"to", "tracks"}});
	REQUIRE(dissolved.at("tracks").size() == 2);
	CHECK(colorOf(client, "tracks", dissolved.at("tracks")[0].get<ObjectId>()) == "#00bb00");
	CHECK(colorOf(client, "tracks", dissolved.at("tracks")[1].get<ObjectId>()) == "#aa0000");
	CHECK(lastEvent(client, "track.added").at("track").at("color") == "#aa0000");
	REQUIRE(dissolved.at("parts").size() == 2);
	for (const Json& part : dissolved.at("parts"))
		CHECK(colorOf(client, "midiParts", part.get<ObjectId>()) == "#123456");

	// Bounce MIDI: the part has the first part's color.
	const ObjectId second = addPart(3840, "#654321");
	const ObjectId third = addPart(7680, "#abcdef");
	const Json bounced = run(client, "midi.bounce", {{"parts", {third, second}}}).at("parts");
	REQUIRE(bounced.size() == 1);
	CHECK(colorOf(client, "midiParts", bounced[0].get<ObjectId>()) == "#654321");

	// Merge MIDI in Loop: the new track at the end gets the color after the last track's.
	const Json merged = run(client, "midi.merge", {{"start", 0}, {"end", 480000}, {"tracks", {track}}}).at("tracks");
	REQUIRE(merged.size() == 1);
	CHECK(colorOf(client, "tracks", merged[0].get<ObjectId>()) == "#00bb00");
}

namespace
{
	// The project window of the app (test::UiApp), driven with ui::Automation as MCP's UI tools drive it.
	struct ProjectWindow
	{
		explicit ProjectWindow(bool pseudoLocalized = false, ui::Size size = {1024, 500}, float dpRatio = 1.0F)
			: app(size, pseudoLocalized), display(app.appUi().showProject())
		{
			app.setDpRatio(dpRatio);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		void click(const std::string& selector)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		Rml::Element* find(const std::string& selector)
		{
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
					return found;
			return nullptr;
		}

		// The colors of the events in the display's lanes, by lane.
		std::vector<std::vector<uint32_t>> laneColors()
		{
			std::vector<std::vector<uint32_t>> colors;
			if (auto* lanes = dynamic_cast<ui::EventLanes*>(find("event-lanes.events")))
				for (const ui::EventLanes::Lane& lane : lanes->lanes())
				{
					colors.emplace_back();
					for (const ui::TimeSpan& span : lane.events)
						colors.back().push_back(span.color);
				}
			return colors;
		}

		Json project() { return app.call("project.get"); }

		test::UiApp app; // 1024 by 500, with room for the toolbar's color menu
		ui::EventDisplay& display;
	};
}

TEST_CASE("the track list and the event display show track and event colors", "[ui]")
{
	ProjectWindow window;
	const auto audio = window.app.call("track.add", {{"type", "audio"}, {"color", "#204060"}}).at("track").at("id");
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id");
	const auto part =
		window.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 3840}}).at("part").at("id");
	window.app.call("midiPart.add", {{"track", midi}, {"position", 7680}, {"length", 3840}});
	const std::string strip = "#track-list listitem[value=\"" + audio.dump() + "\"] .track-color";
	REQUIRE(window.app.waitUntil([&] { return window.elements(strip).size() == 1; }));

	// The color strip has the track's color, which the style sheets don't know: code sets it as user data.
	CHECK(window.elements(strip).at(0).at("attributes").at("color") == "#204060");
	Rml::Element* element = window.find(strip);
	REQUIRE(element != nullptr);
	REQUIRE(element->GetProperty("background-color") != nullptr);
	CHECK(element->GetProperty("background-color")->Get<Rml::Colourb>() == Rml::Colourb(0x20, 0x40, 0x60, 255));

	// The parts follow their track's color (none: the style sheet's), until one has its own.
	REQUIRE(
		window.app.waitUntil([&] { return window.laneColors().size() == 2 && window.laneColors()[1].size() == 2; }));
	CHECK(window.laneColors()[1] == std::vector<uint32_t>{0, 0});
	window.app.call("track.set", {{"track", midi}, {"color", "#ff8000"}});
	REQUIRE(
		window.app.waitUntil([&] { return window.laneColors()[1] == std::vector<uint32_t>{0xff8000ff, 0xff8000ff}; }));
	window.app.call("event.set", {{"events", {part}}, {"color", "#00ff00"}});
	REQUIRE(
		window.app.waitUntil([&] { return window.laneColors()[1] == std::vector<uint32_t>{0x00ff00ff, 0xff8000ff}; }));

	// Back to the default color: the strip shows nothing of its own, and loses the attribute that themes select
	// (#1314).
	window.app.call("track.set", {{"track", audio}, {"color", nullptr}});
	REQUIRE(window.app.waitUntil(
		[&] { return !window.elements(strip).at(0).value("attributes", Json::object()).contains("color"); }));
	CHECK(window.find(strip)->GetLocalProperty("background-color") == nullptr);
}

TEST_CASE("Tracks and Folder Tracks tint the track list's rows in their tracks' colors", "[ui]")
{
	ProjectWindow window;
	const auto folder = window.app.call("track.add", {{"type", "folder"}, {"color", "#204060"}}).at("track").at("id");
	const auto audio = window.app.call("track.add", {{"type", "audio"}, {"color", "#ff8000"}}).at("track").at("id");
	const auto plain = window.app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const auto row = [](const Json& track) { return "#track-list listitem[value=\"" + track.dump() + "\"]"; };
	REQUIRE(window.app.waitUntil([&] { return window.elements(row(plain)).size() == 1; }));
	// The background-color code gives the row, the track's color with the strength as its alpha, or none: the
	// theme's.
	const auto tint = [&](const Json& track) -> std::optional<Rml::Colourb>
	{
		Rml::Element* found = window.find(row(track));
		if (found == nullptr)
			return std::nullopt;
		const Rml::PropertyMap& own = found->GetLocalStyleProperties();
		const auto color = own.find(Rml::PropertyId::BackgroundColor);
		return color != own.end() ? std::optional(color->second.Get<Rml::Colourb>()) : std::nullopt;
	};

	// Off at first (reference manual pp. 1621-1622).
	for (const Json& track : {folder, audio, plain})
		CHECK(!tint(track).has_value());
	// Tracks tints the rows of tracks with a color, at the color strength, 50 % at first; not folders.
	window.app.call("settings.set", {{"key", "ui.colorizeTracks"}, {"value", true}});
	REQUIRE(window.app.waitUntil([&] { return tint(audio) == Rml::Colourb(0xff, 0x80, 0x00, 128); }));
	CHECK(!tint(folder).has_value());
	CHECK(!tint(plain).has_value());
	// Folder Tracks the folders' rows.
	window.app.call("settings.set", {{"key", "ui.colorizeFolderTracks"}, {"value", true}});
	REQUIRE(window.app.waitUntil([&] { return tint(folder) == Rml::Colourb(0x20, 0x40, 0x60, 128); }));
	window.app.call("settings.set", {{"key", "ui.colorStrength"}, {"value", 20}});
	REQUIRE(window.app.waitUntil([&] { return tint(folder) == Rml::Colourb(0x20, 0x40, 0x60, 51); }));
	CHECK(tint(audio) == Rml::Colourb(0xff, 0x80, 0x00, 51));
	// The tint follows the track's color.
	window.app.call("track.set", {{"track", audio}, {"color", "#00ff00"}});
	REQUIRE(window.app.waitUntil([&] { return tint(audio) == Rml::Colourb(0x00, 0xff, 0x00, 51); }));
	window.app.call("track.set", {{"track", audio}, {"color", nullptr}});
	REQUIRE(window.app.waitUntil([&] { return !tint(audio).has_value(); }));
	window.app.call("settings.set", {{"key", "ui.colorizeFolderTracks"}, {"value", false}});
	REQUIRE(window.app.waitUntil([&] { return !tint(folder).has_value(); }));
	// Tinted rows have the class colorized, which the themes select.
	CHECK(window.find(row(folder))->IsClassSet("colorized") == false);
	window.app.call("track.set", {{"track", audio}, {"color", "#00ff00"}});
	REQUIRE(window.app.waitUntil([&] { return window.find(row(audio))->IsClassSet("colorized"); }));
}

TEST_CASE("Tracks and Folder Tracks tint the inspector's name and Basics in the track's color", "[ui]")
{
	ProjectWindow window;
	window.app.appUi().docking().open("inspector");
	const auto folder = window.app.call("track.add", {{"type", "folder"}, {"color", "#204060"}}).at("track").at("id");
	const auto audio = window.app.call("track.add", {{"type", "audio"}, {"color", "#ff8000"}}).at("track").at("id");
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 2; }));
	// The background-color code gives the element, the track's color with the strength as its alpha, or none.
	const auto tint = [&](const std::string& selector) -> std::optional<Rml::Colourb>
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		Rml::Element* found = window.find(".inspector " + selector);
		if (found == nullptr)
			return std::nullopt;
		const Rml::PropertyMap& own = found->GetLocalStyleProperties();
		const auto color = own.find(Rml::PropertyId::BackgroundColor);
		return color != own.end() ? std::optional(color->second.Get<Rml::Colourb>()) : std::nullopt;
	};
	const auto both = [&](std::optional<Rml::Colourb> expected)
	{ return tint(".inspector-header") == expected && tint("[section=basics]") == expected; };

	// Off at first (reference manual pp. 1621-1622).
	window.app.appUi().trackList()->select({audio.get<uint64_t>()});
	REQUIRE(
		window.app.waitUntil([&] { return window.find(".inspector .inspector-color[color=\"#ff8000\"]") != nullptr; }));
	CHECK(both(std::nullopt));
	// Tracks tints a track's name and Basics, which hold its controls, at the color strength.
	window.app.call("settings.set", {{"key", "ui.colorizeTracks"}, {"value", true}});
	REQUIRE(window.app.waitUntil([&] { return both(Rml::Colourb(0xff, 0x80, 0x00, 128)); }));
	CHECK(window.find(".inspector .inspector-header")->IsClassSet("colorized"));
	window.app.call("settings.set", {{"key", "ui.colorStrength"}, {"value", 20}});
	REQUIRE(window.app.waitUntil([&] { return both(Rml::Colourb(0xff, 0x80, 0x00, 51)); }));
	window.app.call("track.set", {{"track", audio}, {"color", "#00ff00"}});
	REQUIRE(window.app.waitUntil([&] { return both(Rml::Colourb(0x00, 0xff, 0x00, 51)); }));
	window.app.call("track.set", {{"track", audio}, {"color", nullptr}});
	REQUIRE(window.app.waitUntil([&] { return both(std::nullopt); }));
	CHECK_FALSE(window.find(".inspector .inspector-header")->IsClassSet("colorized"));

	// A folder's only with Folder Tracks.
	window.app.appUi().trackList()->select({folder.get<uint64_t>()});
	REQUIRE(
		window.app.waitUntil([&] { return window.find(".inspector .inspector-color[color=\"#204060\"]") != nullptr; }));
	CHECK(!tint(".inspector-header").has_value());
	window.app.call("settings.set", {{"key", "ui.colorizeFolderTracks"}, {"value", true}});
	REQUIRE(window.app.waitUntil([&] { return tint(".inspector-header") == Rml::Colourb(0x20, 0x40, 0x60, 51); }));
	window.app.call("settings.set", {{"key", "ui.colorizeFolderTracks"}, {"value", false}});
	REQUIRE(window.app.waitUntil([&] { return !tint(".inspector-header").has_value(); }));
}

TEST_CASE("a colorized folder row in the default theme keeps its color strip a bar, its tint showing", "[ui]")
{
	ProjectWindow window;
	const auto folder = window.app.call("track.add", {{"type", "folder"}, {"color", "#204060"}}).at("track").at("id");
	const std::string row = "#track-list listitem[value=\"" + folder.dump() + "\"]";
	REQUIRE(window.app.waitUntil([&] { return window.elements(row).size() == 1; }));
	const auto widths = [&]
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		Rml::Element* item = window.find(row);
		Rml::Element* strip = window.find(row + " .track-color");
		return std::pair{
			item != nullptr ? item->GetBox().GetSize().x : 0.0F, strip != nullptr ? strip->GetBox().GetSize().x : 0.0F};
	};
	// The theme stretches a colored folder's strip across its row (#1314), which would cover the row's tint.
	REQUIRE(window.app.waitUntil([&] { return widths().second > widths().first / 2; }));
	// Colorized, the strip is a bar again: the tint behind it shows.
	window.app.call("settings.set", {{"key", "ui.colorizeFolderTracks"}, {"value", true}});
	REQUIRE(window.app.waitUntil([&] { return widths().second < 10.0F; }));
	CHECK(widths().second > 0.0F);
}

TEST_CASE("a track color that isn't #rrggbb tints no track list row", "[ui]")
{
	ProjectWindow window;
	const test::TempDir dir;
	// A project file's GNUbase entry is loaded without checking its colors; track.add takes #rrggbb only.
	std::vector<Json> ids;
	for (const char* color : {"#000001", "#000002", "#000003"})
		ids.push_back(window.app.call("track.add", {{"type", "audio"}, {"color", color}}).at("track").at("id"));
	const std::string file = (dir.path() / "colors.dawproject").u8string();
	window.app.call("project.save", {{"path", file}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	size_t replaced = 0;
	const std::function<void(Json&)> replace = [&](Json& value)
	{
		if (value.is_string() && (value == "#000001" || value == "#000002"))
		{
			value = value == "#000001" ? "red" : "#abcd";
			++replaced;
		}
		else if (value.is_structured())
		{
			for (Json& child : value)
				replace(child);
		}
	};
	replace(extension);
	REQUIRE(replaced == 2);
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	window.app.call("project.load", {{"path", file}});
	window.app.call("settings.set", {{"key", "ui.colorizeTracks"}, {"value", true}});

	const auto row = [&](const Json& track)
	{ return window.find("#track-list listitem[value=\"" + track.dump() + "\"]"); };
	REQUIRE(window.app.waitUntil([&] { return row(ids.at(2)) != nullptr && row(ids.at(2))->IsClassSet("colorized"); }));
	// The background-color code gives the row, not the style sheets'.
	const auto tinted = [&](const Json& track)
	{ return row(track)->GetLocalStyleProperties().contains(Rml::PropertyId::BackgroundColor); };
	CHECK(tinted(ids.at(2)));
	for (size_t i = 0; i < 2; ++i)
	{
		INFO(i);
		REQUIRE(row(ids.at(i)) != nullptr);
		CHECK(!row(ids.at(i))->IsClassSet("colorized"));
		CHECK(!tinted(ids.at(i)));
	}
}

TEST_CASE("the color menu colors the selected events, or else the selected tracks", "[ui]")
{
	ProjectWindow window;
	window.app.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	const auto audio = window.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = window.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 3840}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 2; }));

	// At 1024 pixels the toolbar has no room for its color section after the quantize section, which goes here.
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "quantize", true);
	window.app.shell().step(std::chrono::milliseconds(0));

	// With tracks selected and no events: the colors of the set, and Set Track Color to Default.
	window.app.appUi().trackList()->select({audio, midi});
	window.click("#select-color");
	const Json items = window.elements("#color-menu menuitem");
	REQUIRE(items.size() == 3);
	CHECK(items[0].value("text", "") == "Set Track Color to Default");
	CHECK(items[1].at("attributes").at("title") == "Warm"); // swatches, without Select Colors by Name
	CHECK(items[2].at("attributes").at("color") == "#2040e0");
	window.click("#color-menu menuitem[color=\"#2040e0\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color") == "#2040e0"; }));
	CHECK(window.project().at("tracks")[0].at("color") == "#2040e0");
	CHECK(window.app.call("history.get").at("steps").back().at("action") == "Colorize Tracks");

	// With an event selected, the color goes to it, and Set Event Color to Track takes it away again.
	window.display.select({part});
	window.click("#select-color");
	CHECK(window.elements("#color-menu menuitem").at(0).value("text", "") == "Set Event Color to Track");
	window.click("#color-menu menuitem[color=\"#e04020\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("midiParts")[0].at("color") == "#e04020"; }));
	CHECK(window.project().at("tracks")[1].at("color") == "#2040e0");
	window.click("#select-color");
	window.click("#color-menu menuitem[color=\"\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("midiParts")[0].at("color").is_null(); }));

	// Without events selected, Set Track Color to Default.
	window.display.select({});
	window.app.appUi().trackList()->select({midi});
	window.click("#select-color");
	window.click("#color-menu menuitem[color=\"\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color").is_null(); }));
	CHECK(window.project().at("tracks")[0].at("color") == "#2040e0");
}

TEST_CASE("the color menu colors the audio event of a mixed selection and leaves the video event alone", "[ui]")
{
	ProjectWindow window;
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "quantize", true); // room for #select-color
	window.app.call("project.set", {{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}}}});
	const auto audio = window.app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media =
		window.app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto event =
		window.app
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 0}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	const test::TempDir dir;
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const Json videoMedia = window.app.call("media.add", {{"path", avi.u8string()}}).at("media");
	const auto videoTrack =
		window.app.call("track.add", {{"type", "video"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto video =
		window.app
			.call("videoEvent.add",
				{{"media", videoMedia.at("id")}, {"track", videoTrack}, {"position", 48000}, {"end", 144000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json project = window.display.project();
			return !project.value("audioEvents", Json::array()).empty() &&
				!project.value("videoEvents", Json::array()).empty();
		}));

	window.display.select({event, video});
	window.click("#select-color");
	CHECK(window.elements("#color-menu menuitem").at(0).value("text", "") == "Set Event Color to Track");
	window.click("#color-menu menuitem[color=\"#e04020\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("audioEvents")[0].at("color") == "#e04020"; }));
	const Json videos = window.project().at("videoEvents");
	REQUIRE(videos.size() == 1);
	CHECK(videos[0].at("id") == video);
	CHECK(videos[0].at("position") == 48000);
	CHECK(videos[0].at("end") == 144000);
	CHECK(videos[0].at("offset") == 0);
}

TEST_CASE("the color menu's reset item takes its text from the string table", "[ui]")
{
	// #52, docs/features/localization.md: Set Track Color to Default and Set Event Color to Track come from the
	// colorMenu.* messages, so that a translation and pseudo mode reach them. The window is CI's 1024 by 500 in
	// pixels, at half the dp ratio, so that the toolbar's color section has room for the longer pseudo-localized
	// text where CI's monitor leaves the main window 1024 pixels wide.
	ProjectWindow window{true, {1024, 500}, 0.5F};
	const auto audio = window.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = window.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 3840}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 2; }));
	REQUIRE(window.app.waitUntil([&] { return !window.elements("#select-color").empty(); }));
	const ui::StringTable& strings = window.app.appUi().strings();

	// The item that resets, the only one without a color of its own.
	const auto resetItem = [&window]() -> Json
	{
		for (const Json& item : window.elements("#color-menu menuitem"))
			if (item.value("attributes", Json::object()).value("color", "#ffffff").empty())
				return item;
		return {};
	};

	// With tracks selected and no events: the reset item resets the tracks.
	window.app.appUi().trackList()->select({audio, midi});
	window.click("#select-color");
	REQUIRE(window.app.waitUntil([&resetItem] { return !resetItem().is_null(); }));
	INFO(resetItem().dump());
	CHECK(resetItem().value("text", "") == strings.text("colorMenu.setTrackToDefault"));
	window.click("#color-menu menuitem[color=\"\"]"); // closes the menu

	// With an event selected, the reset item makes it follow its track again.
	window.display.select({part});
	window.click("#select-color");
	REQUIRE(window.app.waitUntil([&resetItem] { return !resetItem().is_null(); }));
	INFO(resetItem().dump());
	CHECK(resetItem().value("text", "") == strings.text("colorMenu.setEventToTrack"));
	window.click("#color-menu menuitem[color=\"\"]");
}

TEST_CASE("Select Colors by Name lists the color panes' colors by name, else they show swatches", "[ui]")
{
	ProjectWindow window;
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "quantize", true); // room for #select-color
	window.app.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	const auto audio = window.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 1; }));
	window.app.appUi().trackList()->select({audio});
	const auto byName = [&window]
	{ return window.app.call("settings.get", {{"key", "ui.selectColorsByName"}}).at("value"); };
	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	const auto colorsSetup = [&]
	{
		window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
		REQUIRE(window.app.waitUntil(open));
		window.click("#colors-options-tab");
	};

	// At first the panes show the colors as swatches, each with its name as its tooltip (reference manual p. 118).
	CHECK(byName() == false);
	window.click("#select-color");
	CHECK(window.find("#color-menu")->IsClassSet("swatches"));
	Json items = window.elements("#color-menu menuitem");
	REQUIRE(items.size() == 3);
	CHECK(items[0].value("text", "") == "Set Track Color to Default");
	CHECK(items[1].value("text", "").empty());
	CHECK(items[1].at("attributes").at("title") == "Warm");
	CHECK(items[1].at("box").at("y") == items[2].at("box").at("y")); // side by side
	CHECK(items[0].at("box").at("y") < items[1].at("box").at("y"));
	window.click("#color-menu menuitem[color=\"#e04020\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[0].at("color") == "#e04020"; }));

	// The Options tab's Select Colors by Name: Cancel drops a change, Apply sets it.
	colorsSetup();
	CHECK(!window.find("#colors-by-name")->HasAttribute("checked"));
	window.click("#colors-by-name");
	window.click("#colors-cancel");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(byName() == false);
	colorsSetup();
	window.click("#colors-by-name");
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(byName() == true);

	// Now the panes list the colors by name.
	window.click("#select-color");
	CHECK(!window.find("#color-menu")->IsClassSet("swatches"));
	items = window.elements("#color-menu menuitem");
	REQUIRE(items.size() == 3);
	CHECK(items[1].value("text", "") == "Warm");
	CHECK(!items[1].at("attributes").contains("title"));
	CHECK(items[1].at("box").at("y") < items[2].at("box").at("y")); // a row each
	window.click("#color-menu menuitem[color=\"#2040e0\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[0].at("color") == "#2040e0"; }));

	// The dialog shows the option as set.
	colorsSetup();
	CHECK(window.find("#colors-by-name")->HasAttribute("checked"));
	window.click("#colors-cancel");
}

TEST_CASE("Alt-click on a track's color strip or the inspector's Basics header colors that one track", "[ui]")
{
	ProjectWindow window;
	window.app.appUi().docking().open("inspector");
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "quantize", true); // room for #select-color
	window.app.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	const auto audio = window.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = window.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 3840}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 2; }));
	const auto altClick = [&window](const std::string& selector)
	{
		window.app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {"alt"});
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto open = [&window]
	{
		const Rml::Element* menu = window.find("#color-menu");
		return menu != nullptr && menu->IsClassSet("open");
	};

	// The Choose Track Color pane on the strip of a track that isn't selected, with an event selected elsewhere: its
	// color goes to that track alone, not to the selected track or event (reference manual p. 113).
	window.app.appUi().trackList()->select({audio});
	window.display.select({part});
	altClick("#track-list listitem[value=\"" + std::to_string(midi) + "\"] .track-color");
	REQUIRE(open());
	const Json items = window.elements("#color-menu menuitem");
	REQUIRE(items.size() == 3);
	CHECK(items[0].value("text", "") == "Set Track Color to Default");
	window.click("#color-menu menuitem[color=\"#2040e0\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color") == "#2040e0"; }));
	CHECK(window.project().at("tracks")[0].at("color").is_null());
	CHECK(window.project().at("midiParts")[0].at("color").is_null());
	CHECK(window.app.call("history.get").at("steps").back().at("action") == "Colorize Tracks");

	// The toolbar's menu colors the selection again afterwards.
	window.display.select({});
	window.app.appUi().trackList()->select({audio});
	window.click("#select-color");
	window.click("#color-menu menuitem[color=\"#e04020\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[0].at("color") == "#e04020"; }));
	CHECK(window.project().at("tracks")[1].at("color") == "#2040e0");

	// The row left of the track's name opens the pane as well; Set Track Color to Default.
	Rml::Element* name = window.find("#track-list listitem[value=\"" + std::to_string(midi) + "\"] .track-name");
	REQUIRE(name != nullptr);
	window.app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{static_cast<int>(name->GetAbsoluteLeft()) - 2,
				static_cast<int>(name->GetAbsoluteTop() + (name->GetBox().GetSize().y / 2))}},
		ui::MouseButton::Left, 1, {"alt"});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(open());
	window.click("#color-menu menuitem[color=\"\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color").is_null(); }));
	CHECK(window.project().at("tracks")[0].at("color") == "#e04020");

	// The inspector's Basics header colors the track the inspector shows, and Alt-click doesn't close the section.
	window.app.appUi().trackList()->select({midi});
	window.app.shell().step(std::chrono::milliseconds(0));
	altClick(".inspector [section=basics] .section-header");
	REQUIRE(open());
	CHECK_FALSE(window.find(".inspector [section=basics]")->IsClassSet("collapsed"));
	window.click("#color-menu menuitem[color=\"#2040e0\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color") == "#2040e0"; }));
	CHECK(window.project().at("tracks")[0].at("color") == "#e04020");

	// The theme stretches a selected, colored track's strip across its row: right of the name it opens no pane. The
	// track list learns the color from the engine's event, after project.get already answers with it.
	const std::string row = "#track-list listitem[value=\"" + std::to_string(midi) + "\"]";
	REQUIRE(window.app.waitUntil([&] { return window.find(row + " .track-color[color=\"#2040e0\"]") != nullptr; }));
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE_FALSE(open());
	Rml::Element* strip = window.find(row + " .track-color");
	name = window.find(row + " .track-name");
	REQUIRE(strip != nullptr);
	REQUIRE(name != nullptr);
	const float y = strip->GetAbsoluteTop() + (strip->GetBox().GetSize().y / 2);
	int x = -1; // the first point right of the name where the strip is on top
	for (int at = static_cast<int>(name->GetAbsoluteLeft() + name->GetBox().GetSize().x);
		at < static_cast<int>(strip->GetAbsoluteLeft() + strip->GetBox().GetSize().x) && x < 0; ++at)
		if (strip->GetContext()->GetElementAtPoint(Rml::Vector2f(static_cast<float>(at), y)) == strip)
			x = at;
	REQUIRE(x >= 0);
	window.app.ui().click(std::nullopt, {"", 0, ui::Point{x, static_cast<int>(y)}}, ui::MouseButton::Left, 1, {"alt"});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(open());
}

TEST_CASE("Alt-click on the Basics header of an inspector in a window of its own colors its track", "[ui]")
{
	ProjectWindow window;
	ui::Docking& docking = window.app.appUi().docking();
	docking.open("inspector");
	docking.setFloating("inspector", true);
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(docking.windowOf("inspector") != nullptr);
	const ui::WindowId panel = docking.windowOf("inspector")->id();
	window.app.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	window.app.call("track.add", {{"type", "audio"}});
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.elements("#track-list listitem").size() == 2; }));
	window.app.appUi().trackList()->select({midi});
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto click = [&window, panel](const std::string& selector, const std::vector<std::string>& modifiers)
	{
		window.app.ui().click(panel, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto elements = [&window, panel](const std::string& selector)
	{ return window.app.ui().dom(panel, selector, 0).at("elements"); };

	// The Choose Track Color pane opens in the inspector's window, for the track it shows, and the section stays open
	// (reference manual p. 113).
	click(".inspector [section=basics] .section-header", {"alt"});
	REQUIRE(elements("#color-menu.open").size() == 1);
	CHECK(elements("#color-menu menuitem").size() == 3);
	click("#color-menu menuitem[color=\"#2040e0\"]", {});
	REQUIRE(window.app.waitUntil([&] { return window.project().at("tracks")[1].at("color") == "#2040e0"; }));
	CHECK(window.project().at("tracks")[0].at("color").is_null());
	CHECK(elements(".inspector [section=basics].collapsed").empty());
}

TEST_CASE("the color tool's button shows its color, the wheel steps it, and Ctrl-click opens the pane", "[ui]")
{
	ProjectWindow window;
	window.app.call("project.set",
		{{"colors", {{{"name", "Warm"}, {"color", "#e04020"}}, {{"name", "Cold"}, {"color", "#2040e0"}}}}});
	const auto midi = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	// A bar: two seconds at 120 BPM, 200 dp.
	window.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}});
	REQUIRE(window.app.waitUntil([&] { return !window.laneColors().empty() && !window.laneColors()[0].empty(); }));
	const auto strip = [&window]() -> std::optional<Rml::Colourb>
	{
		Rml::Element* found = window.find("button[tool=color] .tool-color");
		const Rml::Property* color = found != nullptr ? found->GetLocalProperty("background-color") : nullptr;
		return color != nullptr ? std::optional<Rml::Colourb>(color->Get<Rml::Colourb>()) : std::nullopt;
	};

	// The toolbar's button chooses the tool and shows its color, the color set's first (reference manual p. 114).
	window.click("button[tool=color]");
	CHECK(window.display.tool() == ui::Tool::Color);
	REQUIRE(window.app.waitUntil([&] { return strip() == Rml::Colourb(0xe0, 0x40, 0x20, 255); }));
	// The wheel over it steps through the set.
	window.app.ui().wheel(std::nullopt, {"button[tool=color]", 0, std::nullopt}, 0.0F, 1.0F, {});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.display.toolColor() == "#2040e0");
	CHECK(strip() == Rml::Colourb(0x20, 0x40, 0xe0, 255));

	// Ctrl/Cmd and a click on the part opens the Choose Event Color pane for it, and a click colors it with the tool.
	const auto clickPart = [&window](const std::vector<std::string>& modifiers)
	{
		// A second in, the middle of the part's bar.
		Rml::Element* lanes = window.find("event-lanes.events");
		const double x = (1.0 - window.display.view().start) / window.display.view().scale;
		window.app.ui().click(std::nullopt,
			{"", 0,
				ui::Point{
					static_cast<int>(lanes->GetAbsoluteLeft() + x), static_cast<int>(lanes->GetAbsoluteTop()) + 10}},
			ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	clickPart({"ctrl"});
	REQUIRE(window.find("#color-menu")->IsClassSet("open"));
	CHECK(window.elements("#color-menu menuitem").at(0).value("text", "") == "Set Event Color to Track");
	window.click("#color-menu menuitem[color=\"#e04020\"]");
	REQUIRE(window.app.waitUntil([&] { return window.project().at("midiParts")[0].at("color") == "#e04020"; }));
	window.display.select({});
	window.app.shell().step(std::chrono::milliseconds(0));
	clickPart({});
	REQUIRE(window.app.waitUntil([&] { return window.project().at("midiParts")[0].at("color") == "#2040e0"; }));
}

TEST_CASE("the project colors setup dialog edits the project's color set", "[ui]")
{
	ProjectWindow window;
	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	REQUIRE(window.elements("#project-colors > listitem").size() == 16);
	CHECK(window.elements("#color-picker").at(0).at("attributes").at("value") ==
		window.project().at("colors")[0].at("color"));

	// Remove the first color, duplicate the new first, and recolor the copy through the picker's red field.
	window.click("#project-colors > listitem[value=\"1\"]");
	window.click("#color-remove");
	window.click("#color-duplicate");
	CHECK(window.elements("#project-colors > listitem").size() == 16);
	auto* picker = window.find("#color-picker");
	picker->SetAttribute("value", "#123456");
	Rml::Dictionary parameters;
	parameters["value"] = Rml::String("#123456");
	picker->DispatchEvent(Rml::EventId::Change, parameters);
	window.click("#color-insert");
	CHECK(window.elements("#project-colors > listitem").size() == 17);
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));

	const Json factory = window.app.call("project.factoryColors").at("colors");
	const Json colors = window.project().at("colors");
	REQUIRE(colors.size() == 17);
	CHECK(colors[0] == factory[1]);
	CHECK(colors[1].at("name") == factory[1].at("name"));
	CHECK(colors[1].at("color") == "#123456");
	CHECK(colors[2].at("color") == "#808080");
	CHECK(colors[3] == factory[2]);

	// One undo step; Reset to Factory Settings and Cancel change nothing.
	CHECK(window.app.call("history.get").at("steps").back().at("action") == "Change project");
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	window.click("#colors-factory");
	CHECK(window.elements("#project-colors > listitem").size() == 16);
	window.click("#colors-cancel");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors") == colors);
}

TEST_CASE("the project colors setup dialog renames colors and resets one to its factory color", "[ui]")
{
	ProjectWindow window;
	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	// Types a name over the old one in the name field.
	const auto rename = [&window](const std::string& name)
	{
		window.click("#color-name");
		window.app.ui().key(std::nullopt, "Mod+A");
		window.app.ui().text(std::nullopt, name);
		window.app.shell().step(std::chrono::milliseconds(0));
	};

	// The name field renames the selected color, and its row in the list with it.
	window.click("#project-colors > listitem[value=\"3\"]");
	rename("Kick");
	CHECK(window.elements("#project-colors > listitem[value=\"3\"]").at(0).value("text", "") == "Kick");

	// Reset Color gives the selected color the factory name and color in its place.
	const Json factory = window.app.call("project.factoryColors").at("colors");
	window.click("#project-colors > listitem[value=\"2\"]");
	rename("Snare");
	window.click("#color-picker .color-field");
	CHECK(window.elements("#color-picker").at(0).at("attributes").at("value") != factory[1].at("color"));
	window.click("#color-reset");
	CHECK(window.elements("#project-colors > listitem[value=\"2\"]").at(0).value("text", "") ==
		factory[1].at("name").get<std::string>());
	CHECK(window.elements("#color-picker").at(0).at("attributes").at("value") == factory[1].at("color"));

	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	const Json colors = window.project().at("colors");
	REQUIRE(colors.size() == factory.size());
	CHECK(colors[1] == factory[1]);
	CHECK(colors[2].at("name") == "Kick");
	CHECK(colors[2].at("color") == factory[2].at("color"));
}

TEST_CASE("the project colors setup dialog's options save the set as the default and reset to it", "[ui]")
{
	ProjectWindow window;
	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	const auto colorsSetup = [&]
	{
		window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
		REQUIRE(window.app.waitUntil(open));
	};
	const auto defaultColors = [&window]
	{ return window.app.call("settings.get", {{"key", "editing.defaultColors"}}).at("value"); };
	const Json factory = window.app.call("project.factoryColors").at("colors");

	// Reset Color Set to Default with no default saved gives the factory set back.
	colorsSetup();
	window.click("#project-colors > listitem[value=\"1\"]");
	window.click("#color-remove");
	REQUIRE(window.elements("#project-colors > listitem").size() == factory.size() - 1);
	window.click("#colors-options-tab");
	window.click("#colors-reset-default");
	CHECK(window.elements("#project-colors > listitem").size() == factory.size());
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors") == factory);

	// Save Color Set as Default (reference manual p. 118) saves the set being edited, not the project's.
	colorsSetup();
	window.click("#project-colors > listitem[value=\"1\"]");
	window.click("#color-remove");
	window.click("#colors-options-tab");
	window.click("#colors-save-default");
	Json saved = factory;
	saved.erase(0);
	CHECK(defaultColors() == saved);
	window.click("#colors-cancel");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors") == factory);

	// New projects get it.
	window.app.call("project.new");
	CHECK(window.project().at("colors") == saved);

	// Reset Color Set to Default takes it in place of the set being edited.
	window.app.call("project.set", {{"colors", factory}});
	colorsSetup();
	window.click("#colors-options-tab");
	window.click("#colors-reset-default");
	CHECK(window.elements("#project-colors > listitem").size() == saved.size());
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors") == saved);
}

TEST_CASE("the project colors setup dialog's presets make sets of 8 to 32 basic colors in tints", "[ui]")
{
	ProjectWindow window;
	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	window.click("#colors-presets-tab");
	const auto choose = [&window](const char* id, const char* value)
	{
		auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(window.find(std::string("#") + id));
		REQUIRE(select != nullptr);
		select->SetValue(value);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto names = [&window]
	{
		std::vector<std::string> list;
		for (const Json& item : window.elements("#project-colors > listitem"))
			list.push_back(item.value("text", ""));
		return list;
	};
	const Json factory = window.app.call("project.factoryColors").at("colors");

	// 8 basic colors around the factory set's hues, its grey last; the new set shows on the tab too (p. 117).
	choose("preset-basic", "8");
	REQUIRE(names().size() == 8);
	CHECK(window.elements("#preset-colors .color-swatch").size() == 8);
	CHECK(names().front() == factory[0].at("name").get<std::string>());
	CHECK(names().back() == factory[15].at("name").get<std::string>());
	const std::vector<std::string> eight = names();
	CHECK(std::set<std::string>(eight.begin(), eight.end()).size() == 8); // no name twice

	// A color changed in the picker changes on the tab as well.
	auto* picker = window.find("#color-picker");
	REQUIRE(picker != nullptr);
	picker->SetAttribute("value", "#123456");
	Rml::Dictionary parameters;
	parameters["value"] = Rml::String("#123456");
	picker->DispatchEvent(Rml::EventId::Change, parameters);
	const Rml::Property* swatch = window.find("#preset-colors .color-swatch")->GetLocalProperty("background-color");
	REQUIRE(swatch != nullptr);
	CHECK(swatch->Get<Rml::Colourb>() == Rml::Colourb(0x12, 0x34, 0x56, 255));

	// Reset to Factory Settings sets the tab back to 16 basic colors in one tint, so choosing 8 again makes 8.
	window.click("#colors-factory");
	REQUIRE(names().size() == 16);
	CHECK(window.find("#preset-basic")->GetAttribute<Rml::String>("value", "") == "16");
	CHECK(window.find("#preset-tints")->GetAttribute<Rml::String>("value", "") == "1");
	CHECK(window.find("#preset-sort")->GetAttribute<Rml::String>("value", "") == "basic");
	choose("preset-basic", "8");
	CHECK(names() == eight);

	// Two tints each, sorted by basic color: each color, then its light tint; by tint: the basic colors first.
	choose("preset-tints", "2");
	REQUIRE(names().size() == 16);
	CHECK(names()[1] == "Light " + names()[0]);
	choose("preset-sort", "tint");
	CHECK(names()[8] == "Light " + names()[0]);

	// 16 basic colors in one tint are the factory set; 32 in 4 tints are 128 colors.
	choose("preset-basic", "32");
	choose("preset-tints", "4");
	CHECK(names().size() == 128);
	choose("preset-basic", "16");
	choose("preset-tints", "1");
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors") == factory);

	// Apply takes the new set: 24 basic colors, all of them valid and different.
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	window.click("#colors-presets-tab");
	choose("preset-basic", "24");
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	const Json colors = window.project().at("colors");
	REQUIRE(colors.size() == 24);
	std::set<std::string> distinct;
	for (const Json& color : colors)
		distinct.insert(color.at("color").get<std::string>());
	CHECK(distinct.size() == 24);
	CHECK(colors[0] == factory[0]);
	CHECK(colors[23] == factory[15]);
}

TEST_CASE("the project colors setup dialog shows the missing project colors and Apply replaces them", "[ui]")
{
	ProjectWindow window;
	const Json factory = window.app.call("project.factoryColors").at("colors");
	const std::string kept = "#010203"; // not in the set: no color replaces it
	const auto colored = [&window](const std::string& color)
	{ return window.app.call("track.add", {{"type", "midi"}, {"color", color}}).at("track").at("id"); };
	colored(factory[1].at("color").get<std::string>());
	colored(kept);
	const auto plain = window.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part =
		window.app.call("midiPart.add", {{"track", plain}, {"position", 0}, {"length", 1920}}).at("part").at("id");
	window.app.call("event.set", {{"events", Json::array({part})}, {"color", factory[2].at("color")}});

	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	window.click("#colors-presets-tab");
	CHECK(window.elements("#missing-colors .color-swatch").empty()); // the project's own set

	// 8 basic colors keep the factory set's first and last; the others are missing, each with the color of the new
	// set nearest to it to replace it (reference manual p. 118).
	auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(window.find("#preset-basic"));
	REQUIRE(select != nullptr);
	select->SetValue("8");
	window.app.shell().step(std::chrono::milliseconds(0));
	const Json missing = window.elements("#missing-colors .color-swatch");
	REQUIRE(missing.size() == 14);
	CHECK(missing[0].at("attributes").at("color") == factory[1].at("color"));
	const auto replacement = [&missing](size_t index)
	{ return std::stoi(missing[index].at("attributes").at("replacement").get<std::string>()); };

	// The mouse over a missing color highlights the color replacing it.
	window.app.ui().move(std::nullopt, {"#missing-colors .color-swatch", 0, std::nullopt});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.elements("#preset-colors .color-swatch.replacement").size() == 1);
	CHECK(window.find("#preset-colors .color-swatch.replacement") ==
		window.find("#preset-colors")->GetChild(replacement(0) - 1));
	window.app.ui().move(std::nullopt, {"#colors-presets-tab", 0, std::nullopt});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.elements("#preset-colors .color-swatch.replacement").empty());

	// Apply gives the tracks and parts in a missing color the color replacing it, in the same undo step.
	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	const Json project = window.project();
	const Json& colors = project.at("colors");
	REQUIRE(colors.size() == 8);
	CHECK(project.at("tracks")[0].at("color") == colors[static_cast<size_t>(replacement(0) - 1)].at("color"));
	CHECK(project.at("tracks")[1].at("color") == kept);
	CHECK(project.at("tracks")[2].at("color").is_null());
	CHECK(project.at("midiParts")[0].at("color") == colors[static_cast<size_t>(replacement(1) - 1)].at("color"));
	CHECK(window.app.call("history.get").at("steps").back().at("action") == "Change project");
	window.app.call("history.undo");
	CHECK(window.project().at("colors") == factory);
	CHECK(window.project().at("tracks")[0].at("color") == factory[1].at("color"));
	CHECK(window.project().at("midiParts")[0].at("color") == factory[2].at("color"));
}

TEST_CASE("the project colors setup dialog gives a color changed in the picker's tracks its new color", "[ui]")
{
	ProjectWindow window;
	const Json factory = window.app.call("project.factoryColors").at("colors");
	const std::string old = factory[1].at("color").get<std::string>();
	window.app.call("track.add", {{"type", "midi"}, {"color", old}});

	const auto open = [&window] { return !window.elements("#project-colors-dialog").empty(); };
	window.app.keys().run("project.colorsSetup", Json::object(), window.app.main(), nullptr);
	REQUIRE(window.app.waitUntil(open));
	window.click("#project-colors > listitem[value=\"2\"]");
	auto* picker = window.find("#color-picker");
	REQUIRE(picker != nullptr);
	picker->SetAttribute("value", "#123456");
	Rml::Dictionary parameters;
	parameters["value"] = Rml::String("#123456");
	picker->DispatchEvent(Rml::EventId::Change, parameters);

	// The old color is missing at once, replaced by the color it was changed to, not by the nearest other one.
	window.click("#colors-presets-tab");
	const Json missing = window.elements("#missing-colors .color-swatch");
	REQUIRE(missing.size() == 1);
	CHECK(missing[0].at("attributes").at("color") == old);
	CHECK(missing[0].at("attributes").at("replacement") == "2");

	window.click("#colors-apply");
	REQUIRE(window.app.waitUntil([&] { return !open(); }));
	CHECK(window.project().at("colors")[1].at("color") == "#123456");
	CHECK(window.project().at("tracks")[0].at("color") == "#123456");
}

TEST_CASE("the list editor colors its events through its event colors menu", "[ui]")
{
	// The list editor has the Event Colors menu too (reference manual pp. 1133-1134, 1249, 1255): the events in its
	// event display in the scheme's colors. Velocity and pitch color the notes, channel every event with a channel,
	// part every event, grid match every event by its grid position in the bar or off the grid, voice the notes by
	// their assigned voice, scale/chords the notes by whether they match the chord event playing at their start;
	// selected events and those of parts that aren't editable keep the style sheets' look.
	ProjectWindow window;
	test::UiApp& app = window.app;
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto note = app.call("note.add",
							 {{"part", part},
								 {"notes",
									 {{{"position", 0}, {"length", 480}, {"pitch", 62}, {"velocity", 64.0 / 127.0},
										 {"channel", 2}}}}})
						  .at("notes")
						  .at(0)
						  .at("id")
						  .get<uint64_t>();
	const auto controller =
		app.call("controller.add",
			   {{"part", part}, {"controllers", {{{"position", 960}, {"number", 7}, {"value", 0.5}, {"channel", 3}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	app.call("track.set", {{"track", track}, {"color", "#2040e0"}});
	REQUIRE(app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	const auto elements = [&](const std::string& selector) { return app.ui().dom(editor, selector, 0).at("elements"); };
	const auto choose = [&](const std::string& item)
	{
		for (const std::string& selector :
			{std::string("#list-event-colors"), "#list-event-colors-menu menuitem" + item})
		{
			app.ui().click(editor, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}
	};
	const auto color = [&](const char* kind, uint64_t id)
	{
		const Json found = elements(
			std::string(".list-editor-rows .list-row[") + kind + "=\"" + std::to_string(id) + "\"] .list-event");
		return found.empty() ? std::string("none")
							 : found.at(0).value("attributes", Json::object()).value("color", std::string());
	};
	const auto scheme = [&] { return app.call("editor.get", {{"editor", "window"}}).at("eventColors"); };
	const Json colors = app.call("settings.get", {{"key", "ui.eventColors"}}).at("value");

	// Velocity at first: the note in its velocity's color, the controller event in the style sheets'.
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("velocity").at(4); })); // velocity 64
	CHECK(color("controller", controller).empty());
	CHECK(elements("#list-event-colors-menu menuitem[event-colors=velocity][checked]").size() == 1);
	CHECK(elements("#list-event-colors").at(0).value("text", "") == "Velocity");

	choose("[event-colors=pitch]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("pitch").at(2); })); // D
	CHECK(scheme() == "pitch");
	CHECK(color("controller", controller).empty());

	choose("[event-colors=channel]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("channel").at(2); }));
	CHECK(color("controller", controller) == colors.at("channel").at(3));

	// Grid Match (p. 1133): an event starting on a grid line in the color of its position in the bar, one off the grid
	// in the palette's last color. The note at the project's start in the first position's, the controller 2 quarters
	// on in the third's, a note one tick after the project's start off the grid.
	app.call("midiPart.set", {{"part", part}, {"length", 4 * time::g_ticksPerQuarter}});
	app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});
	app.call("controller.set",
		{{"part", part}, {"controllers", {{{"id", controller}, {"position", 2 * time::g_ticksPerQuarter}}}}});
	const auto off =
		app.call("note.add",
			   {{"part", part}, {"notes", {{{"position", 1}, {"length", 480}, {"pitch", 64}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	choose("[event-colors=gridMatch]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("gridMatch").at(0); }));
	CHECK(color("controller", controller) == colors.at("gridMatch").at(2));
	REQUIRE(app.waitUntil([&] { return color("note", off) == colors.at("gridMatch").at(16); }));
	CHECK(color("note", off) != color("note", note)); // one tick apart, different colors
	CHECK(scheme() == "gridMatch");
	CHECK(elements("#list-event-colors-menu menuitem[event-colors=gridMatch][checked]").size() == 1);

	// Voice (p. 1133): a note in its assigned voice's color; a controller event keeps the style sheets'.
	app.call("note.set", {{"part", part}, {"notes", {{{"id", note}, {"voice", 2}}}}});
	choose("[event-colors=voice]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("voice").at(2); }));
	CHECK(color("controller", controller).empty());
	CHECK(scheme() == "voice");
	CHECK(elements("#list-event-colors-menu menuitem[event-colors=voice][checked]").size() == 1);

	// Scale/Chords (pp. 1133, 1205-1207): a note in the color of whether it matches the chord event playing at its
	// start, its scale, both or neither, as the Scale Assistant's Use Chord Track takes them. Here a C major chord
	// over a C minor scale: the note, D, is in the scale only.
	app.call("chord.add", {{"position", 0}, {"chord", "C"}});
	app.call("chord.add", {{"position", 0}, {"scale", "C minor"}});
	app.call("chord.setTrack", {{"automaticScales", false}});
	choose("[event-colors=scaleChords]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == colors.at("scaleChords").at(2); }));
	CHECK(color("controller", controller).empty()); // not a note
	CHECK(scheme() == "scaleChords");
	CHECK(elements("#list-event-colors-menu menuitem[event-colors=scaleChords][checked]").size() == 1);

	// Part: every event in its part's color, its own or else its track's, as background-color.
	choose("[event-colors=part]");
	REQUIRE(app.waitUntil([&] { return color("note", note) == "#2040e0"; }));
	CHECK(color("controller", controller) == "#2040e0");
	CHECK(elements("#list-event-colors-menu menuitem[event-colors-setup][disabled]").size() == 1);
	ui::Window* shown = app.shell().find(editor);
	REQUIRE(shown != nullptr);
	Rml::Element* event = nullptr;
	for (int i = 0; i < shown->context().GetNumDocuments() && event == nullptr; ++i)
		event = shown->context().GetDocument(i)->QuerySelector(
			".list-row[controller=\"" + std::to_string(controller) + "\"] .list-event");
	REQUIRE(event != nullptr);
	REQUIRE(event->GetLocalProperty("background-color") != nullptr);
	CHECK(event->GetLocalProperty("background-color")->Get<Rml::Colourb>() == Rml::Colourb(0x20, 0x40, 0xe0, 255));

	// A selected event shows as selected, without the color.
	app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", part}, {"note", note}}}}});
	REQUIRE(app.waitUntil([&] { return color("note", note).empty(); }));
	CHECK(color("controller", controller) == "#2040e0");

	// Setup opens the scheme's setup dialog; the colors it sets go to the events at once.
	choose("[event-colors=channel]");
	// Setup is disabled under Part until the menu follows the new scheme; a click before that does nothing.
	REQUIRE(app.waitUntil(
		[&] { return elements("#list-event-colors-menu menuitem[event-colors-setup][disabled]").empty(); }));
	choose("[event-colors-setup]");
	REQUIRE(app.waitUntil([&] { return !elements("#event-colors-dialog").empty(); }));
	CHECK(elements("#event-colors-dialog .dialog-titlebar").at(0).value("text", "") == "Channel Colors Setup");
	app.ui().click(editor, {"#event-colors-cancel", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return elements("#event-colors-dialog").empty(); }));
	Json changed = colors;
	changed.at("channel").at(3) = "#123456";
	app.call("settings.set", {{"key", "ui.eventColors"}, {"value", changed}});
	REQUIRE(app.waitUntil([&] { return color("controller", controller) == "#123456"; }));

	// The events of a part that isn't editable, as with Active Part, keep the style sheets' look.
	const auto second = app.call("midiPart.add", {{"track", track}, {"position", 3840}, {"length", 3840}})
							.at("part")
							.at("id")
							.get<uint64_t>();
	const auto other =
		app.call("note.add",
			   {{"part", second},
				   {"notes", {{{"position", 0}, {"length", 480}, {"pitch", 64}, {"velocity", 0.5}, {"channel", 1}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	app.call("editor.open", {{"editor", "window"}, {"parts", {part, second}}});
	REQUIRE(app.waitUntil([&] { return color("note", other) == colors.at("channel").at(1); }));
	app.call("editor.set", {{"editor", "window"}, {"activePart", part}, {"editingMode", "activePart"}});
	REQUIRE(app.waitUntil([&] { return color("note", other).empty(); }));
	CHECK(color("controller", controller) == "#123456");
}

TEST_CASE("the project colors setup dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("project.colorsSetup", Json::object(), app.main(), nullptr);
	const auto dialog = [&] { return app.ui().dom(std::nullopt, "#project-colors-dialog", 0).at("elements"); };
	REQUIRE(app.waitUntil([&] { return !dialog().empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	const auto titleFor = [&]
	{
		const Json windows = app.ui().windows();
		for (const Json& window : windows.at("windows"))
			for (const Json& document : window.at("documents"))
				if (std::filesystem::u8path(document.at("source").get<std::string>()).filename() ==
					"project-colors.rml")
					return document.at("title").get<std::string>();
		return std::string();
	};
	CHECK(titleFor() == ui::pseudoLocalize("Project Colors Setup"));
	const auto audit = [&]
	{
		const Json elements = app.ui().dom(std::nullopt, "#project-colors-dialog", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements[0].dump());
		CHECK(test::translatedTree(elements[0]));
	};
	const auto click = [&](const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	audit(); // the Color Set tab, with the colors' names as user data
	click("#colors-presets-tab");
	audit();
	click("#colors-options-tab");
	audit();
	click("#colors-set-tab");
	click("#color-insert"); // a generated color name is user data too
	audit();
	click("#colors-cancel");
	REQUIRE(app.waitUntil([&] { return dialog().empty(); }));
}

TEST_CASE("the event colors setup dialogs have no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.setDpRatio(0.7F);
	ui::EventDisplay& display = app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3840}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId editor = app.appUi().editorWindowId();
	const auto elements = [&](const std::string& selector) { return app.ui().dom(editor, selector, 0).at("elements"); };
	const auto titleFor = [&]
	{
		const Json windows = app.ui().windows();
		for (const Json& window : windows.at("windows"))
			for (const Json& document : window.at("documents"))
				if (std::filesystem::u8path(document.at("source").get<std::string>()).filename() == "event-colors.rml")
					return document.at("title").get<std::string>();
		return std::string();
	};
	for (const auto& [scheme, heading, rows] :
		{std::tuple{"velocity", "Velocity Colors Setup", 8}, std::tuple{"pitch", "Pitch Colors Setup", 12},
			std::tuple{"channel", "Channel Colors Setup", 16}, std::tuple{"gridMatch", "Grid Colors Setup", 17},
			std::tuple{"voice", "Voice Colors Setup", 4}, std::tuple{"scaleChords", "Chord and Scale Colors Setup", 4}})
	{
		INFO(scheme);
		app.call("editor.set", {{"editor", "window"}, {"eventColors", scheme}});
		app.shell().step(std::chrono::milliseconds(0));
		const auto menuOpen = [&]
		{
			const Json menu = app.ui().dom(editor, "#list-event-colors-menu", 0).at("elements");
			return !menu.empty() && menu.at(0).at("visible") == true;
		};
		if (!menuOpen())
		{
			app.ui().click(editor, {"#list-event-colors", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}
		REQUIRE(app.waitUntil(menuOpen));
		app.ui().click(editor, {"#list-event-colors-menu menuitem[event-colors-setup]", 0, std::nullopt},
			ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&] { return !elements("#event-colors-dialog").empty(); }));
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(titleFor() == ui::pseudoLocalize("Event Colors Setup"));
		const Json dialog = app.ui().dom(editor, "#event-colors-dialog", 32).at("elements");
		REQUIRE(dialog.size() == 1);
		INFO(dialog[0].dump());
		CHECK(test::translatedTree(dialog[0]));
		CHECK(elements("#event-colors-list listitem").size() == static_cast<size_t>(rows));
		CHECK(elements("#event-colors-title").at(0).value("text", "") == ui::pseudoLocalize(heading));
		app.ui().click(editor, {"#event-colors-cancel", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&] { return elements("#event-colors-dialog").empty(); }));
	}
}
