// SPDX-License-Identifier: GPL-3.0-or-later
// The media rack (#196, docs/features/media-rack.md) in the app's project window, driven with ui::Automation as MCP's
// UI tools drive it. The OS's folder dialog is left out, since tests can't answer it: favorites come from the engine's
// command. tests/medialibrary_tests.cpp checks the engine's media library.
#include "engine/audiofile/audiofile.h"
#include "engine/midifile/smf.h"
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
namespace fs = std::filesystem;

namespace
{
	using Names = std::vector<std::string>;

	void writeAudio(const fs::path& file, int64_t frames)
	{
		fs::create_directories(file.parent_path());
		engine::WriteOptions options;
		options.sampleRate = 48000.0;
		options.channels = 1;
		const auto writer = engine::AudioFileWriter::create(file.u8string(), options);
		const std::vector<float> samples(static_cast<size_t>(frames), 0.25F);
		writer->write(samples.data(), samples.size());
		writer->close();
	}

	struct Fixture
	{
		test::TempDir dir;
		fs::path loops = dir.path() / "loops";
		test::UiApp app;
		ui::EventDisplay& display;

		explicit Fixture(bool pseudo = false) : app({1000, 680}, pseudo), display(app.appUi().showProject())
		{
			writeAudio(loops / "Bass.wav", 48000);
			writeAudio(loops / "Drums.wav", 96000);
			writeAudio(loops / "deep" / "Snare.wav", 4800);
			engine::midifile::File midi;
			midi.tracks.resize(1);
			midi.tracks[0].events = {
				engine::midifile::channelEvent(0, 0x90, 60, 100), engine::midifile::channelEvent(480, 0x80, 60, 0)};
			midi.tracks[0].end = 480;
			engine::midifile::save(midi, (loops / "Groove.mid").u8string());
			app.keys().run("window.mediaRack", Json::object(), app.main(), nullptr);
			REQUIRE(wait("#media-tile-library"));
		}

		std::string path(const char* name) const { return (loops / name).u8string(); }

		Json elements(const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
		{
			Json shown = Json::array();
			const Json found = app.ui().dom(window, selector, 0);
			for (const Json& each : found.at("elements"))
				if (each.value("visible", true))
					shown.push_back(each);
			return shown;
		}

		bool wait(const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
		{
			return app.waitUntil([&] { return !elements(selector, window).empty(); });
		}

		void click(const std::string& selector, int count = 1, ui::MouseButton button = ui::MouseButton::Left,
			const std::vector<std::string>& modifiers = {}, std::optional<ui::WindowId> window = std::nullopt)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, button, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Names rows(std::optional<ui::WindowId> window = std::nullopt)
		{
			Names names;
			for (const Json& name : elements("#media-list listitem span.name", window))
				names.push_back(name.value("text", ""));
			return names;
		}

		bool shows(const Names& names, std::optional<ui::WindowId> window = std::nullopt)
		{
			const bool shown = app.waitUntil([&] { return rows(window) == names; });
			if (!shown)
				UNSCOPED_INFO(Json(rows(window)).dump());
			return shown;
		}

		// The row with the name.
		std::string row(const std::string& name, std::optional<ui::WindowId> window = std::nullopt)
		{
			const Names all = rows(window);
			const auto found = std::find(all.begin(), all.end(), name);
			REQUIRE(found != all.end());
			return "#media-list listitem[value='" + std::to_string(found - all.begin()) + "'] span.name";
		}

		void page(const std::string& tile, std::optional<ui::WindowId> window = std::nullopt)
		{
			if (elements("#media-tile-" + tile, window).empty())
			{
				click("#media-home", 1, ui::MouseButton::Left, {}, window);
				if (elements("#media-tile-" + tile, window).empty())
				{
					// A tile of the Presets page.
					REQUIRE(wait("#media-tile-presets", window));
					click("#media-tile-presets", 1, ui::MouseButton::Left, {}, window);
				}
			}
			REQUIRE(wait("#media-tile-" + tile, window));
			click("#media-tile-" + tile, 1, ui::MouseButton::Left, {}, window);
		}

		void addFavorite()
		{
			const Json added =
				app.call("mediaLibrary.addFavorite", {{"folder", loops.u8string()}, {"name", "My Loops"}});
			REQUIRE(app.waitUntil([&]
				{ return app.call("job.get", {{"job", added.at("job").at("id")}}).at("job").at("state") == "done"; }));
		}

		void openFavorite()
		{
			page("favorites");
			REQUIRE(wait("button.media-tile.favorite"));
			click("button.media-tile.favorite");
			REQUIRE(shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
		}

		// The parameters of the audition.start commands so far.
		Json previews()
		{
			Json started = Json::array();
			const Json log = app.call("engine.commandLog");
			for (const Json& entry : log.at("commands"))
				if (entry.at("command") == "audition.start")
					started.push_back(entry.at("parameters"));
			return started;
		}

		std::string message()
		{
			const Json shown = elements("#media-message");
			return shown.empty() ? std::string() : shown[0].value("text", "");
		}

		Json project() { return app.call("project.get"); }

		std::string trackType(size_t index)
		{
			const Json tracks = project().at("tracks");
			return index < tracks.size() ? tracks[index].at("type").get<std::string>() : std::string();
		}

		uint64_t addTrack(const std::string& type)
		{
			const size_t lanes = display.laneTracks().size();
			const auto track = app.call("track.add", {{"type", type}}).at("track").at("id").get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.laneTracks().size() == lanes + 1; }));
			app.shell().step(std::chrono::milliseconds(0));
			return track;
		}

		// A point in the event lanes, in dp from their top left corner.
		ui::Target lanes(int x, int y)
		{
			const Json box = elements("event-lanes.events").at(0).at("box");
			return {"", 0, ui::Point{box.at("x").get<int>() + x, box.at("y").get<int>() + y}};
		}

		void drag(const std::string& name, const ui::Target& to)
		{
			app.ui().drag(std::nullopt, {row(name), 0, std::nullopt}, to);
		}

		Json insertsOf(uint64_t track)
		{
			const Json shown = project();
			for (const Json& each : shown.at("tracks"))
				if (each.at("id") == track)
					return app.call("plugin.list", {{"channel", each.at("channel")}}).at("slots");
			return Json::array();
		}

		uint64_t channelOf(uint64_t track)
		{
			const Json shown = project();
			for (const Json& each : shown.at("tracks"))
				if (each.at("id") == track)
					return each.at("channel").get<uint64_t>();
			return 0;
		}

		Json channelValues(uint64_t track)
		{
			const uint64_t channel = channelOf(track);
			const Json shown = project();
			for (const Json& each : shown.at("channels"))
				if (each.at("id") == channel)
					return each;
			return {};
		}

		// The id a media rack row of the kind shows, as the rack takes it: built-in instruments without "builtin:".
		std::string pluginId(const std::string& kind, const std::string& name)
		{
			const Json plugins = app.call("plugins.get");
			for (const Json& plugin : plugins.at("plugins"))
			{
				if (plugin.at("kind").get<std::string>() != kind || plugin.at("name").get<std::string>() != name ||
					plugin.value("hidden", false) || plugin.value("blocklisted", false))
					continue;
				std::string id = plugin.at("id").get<std::string>();
				if (kind == "instrument" && plugin.value("format", std::string()) == "builtin")
					id.erase(0, std::string("builtin:").size());
				return id;
			}
			return {};
		}

		void selectTrack(uint64_t track)
		{
			app.appUi().trackList()->select({track});
			app.shell().step(std::chrono::milliseconds(0));
		}

		bool inspectorShows(uint64_t track)
		{
			std::string name;
			const Json project = app.call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					name = each.at("name").get<std::string>();
			return app.waitUntil(
				[&]
				{
					const Json shown = elements(".inspector textdisplay.inspector-name");
					return !shown.empty() &&
						shown[0].value("attributes", Json::object()).value("value", std::string()) == name;
				});
		}

		// A point inside the element's box near its top left corner, in the main window.
		ui::Point pointIn(const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
		{
			const Json found = elements(selector, window);
			REQUIRE(!found.empty());
			const Json box = found.front().at("box");
			return {box.at("x").get<int>() + 8, box.at("y").get<int>() + 8};
		}

		void dropAt(const std::string& name, const ui::Target& to)
		{
			app.ui().drag(std::nullopt, {row(name), 0, std::nullopt}, to);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A point of one window's pixels in another window's pixels, as captured mouse input stays in the window
		// pressed.
		ui::Point pixelsIn(ui::WindowId from, const ui::Point& at, ui::WindowId to)
		{
			const ui::Window* source = app.shell().find(from);
			const ui::Window* target = app.shell().find(to);
			REQUIRE(source != nullptr);
			REQUIRE(target != nullptr);
			const ui::Rect fromBounds = app.shell().bounds(from);
			const ui::Rect toBounds = app.shell().bounds(to);
			const ui::Size fromPixels = source->pixelSize();
			const ui::Size toPixels = target->pixelSize();
			const double screenX = fromBounds.x + (static_cast<double>(at.x) * fromBounds.width / fromPixels.width);
			const double screenY = fromBounds.y + (static_cast<double>(at.y) * fromBounds.height / fromPixels.height);
			return {static_cast<int>(std::lround((screenX - toBounds.x) * toPixels.width / toBounds.width)),
				static_cast<int>(std::lround((screenY - toBounds.y) * toPixels.height / toBounds.height))};
		}

		// Drops a row of the rack in rackWindow onto a point of the target window, across the windows as on native
		// Wayland or through known window positions as on Windows, macOS and X11.
		void dropIn(const std::string& name, std::optional<ui::WindowId> rackWindow, ui::WindowId target,
			const ui::Point& at, bool wayland)
		{
			const ui::WindowId source = rackWindow.value_or(app.main().id());
			const ui::Target from{row(name, rackWindow), 0, std::nullopt};
			if (wayland)
				app.dragAcross(source, from, target, at);
			else
				app.ui().drag(source, from, {"", 0, pixelsIn(target, at, source)});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Shows the effects page in the rack's window and searches for the delay effect.
		std::string findEffect(std::optional<ui::WindowId> window = std::nullopt)
		{
			page("effects", window);
			REQUIRE(app.waitUntil([&] { return !rows(window).empty(); }));
			click("#media-search", 1, ui::MouseButton::Left, {}, window);
			app.ui().text(window, "delay");
			REQUIRE(app.waitUntil([&] { return rows(window).size() == 1; }));
			return rows(window).front();
		}

		// Saves the channel's inserts as the FX chain preset "Stage", removes the inserts and shows the User Presets
		// page in the rack's window.
		void stageFxChain(uint64_t channel, std::optional<ui::WindowId> window = std::nullopt)
		{
			app.call("channel.saveFxChainPreset", {{"channel", channel}, {"name", "Stage"}});
			REQUIRE(app.waitUntil([&] { return app.call("channel.fxChainPresets").at("presets").size() == 1; }));
			const Json inserts = app.call("plugin.list", {{"channel", channel}}).at("slots");
			for (const Json& slot : inserts)
				app.call("plugin.remove", {{"slot", slot.at("id")}});
			REQUIRE(app.waitUntil([&] { return app.call("plugin.list", {{"channel", channel}}).at("slots").empty(); }));
			click("#media-search", 1, ui::MouseButton::Left, {}, window);
			app.ui().key(window, "Mod+A");
			app.ui().key(window, "Backspace");
			app.shell().step(std::chrono::milliseconds(0));
			click("#media-home", 1, ui::MouseButton::Left, {}, window);
			REQUIRE(wait("#media-tile-userPresets", window));
			click("#media-tile-userPresets", 1, ui::MouseButton::Left, {}, window);
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json names = elements("#media-list listitem span.name", window);
					return names.size() == 1 && names[0].at("text") == "Stage";
				}));
		}
	};
}

TEST_CASE("the media rack finds the files of a favorite folder by text, type and attributes", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	CHECK(f.elements("#media-place")[0].at("text") == "My Loops");
	CHECK(f.elements("#media-message")[0].at("text") == "4 files");
	CHECK(f.elements("#media-list listitem[value='1'] span.col-length").at(0).at("text") == "2 s");

	f.click("#media-search");
	f.app.ui().text(std::nullopt, "bass or snare");
	CHECK(f.shows({"Bass.wav", "Snare.wav"}));
	f.click("#media-search-reset");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Drums.wav"), f.path("Bass.wav")}}, {"attributes", {{"style", "Funk"}}}});
	const auto options = [&f] { return f.elements("#media-filter-style").at(0).at("options"); };
	REQUIRE(f.app.waitUntil([&] { return options().size() == 2; })); // the rack follows other clients
	CHECK(options()[1].at("text") == "Funk (2)");
	f.click("#media-filter-style");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#media-filter-style");
	CHECK(f.shows({"Bass.wav", "Drums.wav"}));

	// Logical hides the attribute lists, and they don't filter then (reference manual p. 791): every file comes
	// back, and switching Logical off brings the filter back.
	f.click("#media-logical-toggle");
	REQUIRE(f.wait("#media-logical-value-0"));
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
	f.click("#media-logical-toggle");
	CHECK(f.shows({"Bass.wav", "Drums.wav"}));

	f.click("#media-filter-reset");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// Back goes where the rack was; a search on the Home page is for the whole library.
	f.click("#media-back");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("#media-home");
	REQUIRE(f.wait("#media-tile-library"));
	f.click("#media-search");
	f.app.ui().text(std::nullopt, "groove");
	CHECK(f.shows({"Groove.mid"}));

	// Remove Favorite in the tile's menu; the folder stays in the library.
	f.click("#media-home");
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite", 1, ui::MouseButton::Right);
	f.click("#media-remove-favorite");
	CHECK(f.app.waitUntil([&f] { return f.elements("button.media-tile.favorite").empty(); }));
	CHECK(f.app.call("mediaLibrary.get").at("files") == 4);
}

TEST_CASE("the media rack's results show the columns it is set up to show", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	const auto header = [&f](const std::string& column)
	{ return !f.elements(".media-columns span.col-" + column).empty(); };
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaColumns"}}).at("value"); };
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"rating", 4}}}});

	// The name, the length and the tempo by default (p. 778), with the file's own values.
	CHECK(header("length"));
	CHECK(header("tempo"));
	CHECK(!header("rating"));
	CHECK(f.elements("#media-list listitem span.col-length").size() == 4);
	CHECK(f.elements("#media-list listitem[value='1'] span.col-length").at(0).at("text") == "2 s");
	CHECK(f.elements(".media-columns span.col-length").at(0).at("text") == "Length");

	// Set up Result Columns shows one more, and the setting keeps it.
	f.click("#media-columns");
	REQUIRE(f.wait("#media-columns-menu"));
	f.click("#media-columns-menu menuitem[media-column=rating]");
	REQUIRE(f.app.waitUntil([&] { return setting().value("all", Json::object()).value("rating", false); }));
	REQUIRE(f.app.waitUntil([&] { return header("rating"); }));
	// The header comes from the rack's own state at once; the rating comes with its answer to the library's change,
	// which a row from before doesn't have yet.
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json rating = f.elements("#media-list listitem[value='0'] span.col-rating");
			return !rating.empty() && rating.at(0).at("text") == "4";
		}));
	CHECK(f.elements(".media-columns span.col-rating").at(0).at("text") == "Rating");

	// Select None leaves the name alone, Use Defaults brings the two back, and All Available shows what the files
	// have a value of.
	f.click("#media-columns");
	f.click("#media-columns-menu #media-columns-none");
	REQUIRE(f.app.waitUntil([&] { return !header("length"); }));
	CHECK(!header("tempo"));
	f.click("#media-columns");
	f.click("#media-columns-menu #media-columns-defaults");
	REQUIRE(f.app.waitUntil([&] { return header("length") && header("tempo"); }));
	CHECK(!header("rating"));
	f.click("#media-columns");
	f.click("#media-columns-menu #media-columns-all");
	REQUIRE(f.app.waitUntil([&] { return header("rating") && header("sampleRate"); }));

	// The columns are those of the media type that the results show: Audio Files keep their own set (p. 778).
	const Json all = setting().value("all", Json::object());
	f.click("#media-type");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#media-type");
	REQUIRE(f.app.waitUntil([&f] { return f.rows().size() == 3; })); // the audio files
	f.click("#media-columns");
	f.click("#media-columns-menu menuitem[media-column=tempo]");
	REQUIRE(f.app.waitUntil([&] { return !header("tempo"); }));
	CHECK(!setting().value("audio", Json::object()).value("tempo", true));
	CHECK(setting().value("all", Json::object()) == all); // the set of every media type stays as it was

	// What another client saves shows at once, and a column left out takes its default.
	f.app.call("settings.set", {{"key", "ui.mediaColumns"}, {"value", {{"audio", {{"rating", true}}}}}});
	REQUIRE(f.app.waitUntil([&] { return header("rating") && header("tempo"); }));
	CHECK(!header("sampleRate"));
}

TEST_CASE("the media rack shows a column of a user attribute whose name is any text", "[ui]")
{
	Fixture f;
	f.addFavorite();
	// A user attribute's name is any text but a line break (p. 800): a quote, a slash and a space too, which no class
	// of a style sheet holds and which ends an attribute that isn't encoded.
	const std::string named = R"(7"/12" take)";
	REQUIRE(f.app.call("mediaLibrary.addUserAttribute", {{"name", named}, {"type", "text"}}).contains("attribute"));
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"user", {{named, "slow"}}}});
	f.openFavorite();
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// The menu names the attribute whole, space and all, and keeps the column under that name.
	f.click("#media-columns");
	REQUIRE(f.wait("#media-columns-menu"));
	f.click("#media-columns-menu menuitem[media-column='7\"/12\" take']");
	REQUIRE(f.app.waitUntil(
		[&f, &named]
		{
			const Json setting = f.app.call("settings.get", {{"key", "ui.mediaColumns"}}).at("value");
			return setting.value("all", Json::object()).value(named, false);
		}));
	// Its title stands above the rows, as the user wrote it.
	REQUIRE(f.app.waitUntil(
		[&f, &named]
		{
			const Json titles = f.elements(".media-columns span[column]");
			return titles.size() == 1 && titles.at(0).at("attributes").value("column", "") == named;
		}));
	CHECK(f.elements(".media-columns span[column]").at(0).at("text") == named);
	// Every row is still there, and the one file with a value shows it.
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
	const Json cells = f.elements("#media-list listitem span[column]");
	REQUIRE(cells.size() == 4);
	CHECK(cells.at(0).at("text") == "slow");
	CHECK(cells.at(1).value("text", "").empty());
}

TEST_CASE("the media rack's default columns fit the width it has", "[ui]")
{
	Fixture f;
	// A file name of about 20 characters, as a name may be.
	writeAudio(f.loops / "Ambient Textures 01.wav", 48000);
	f.addFavorite();
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite");
	REQUIRE(f.shows({"Ambient Textures 01.wav", "Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// Both default columns are there, and neither of them is past the list's right edge (p. 778): the name gives way
	// to them, and they are as narrow as their values need.
	const Json list = f.elements("#media-list").at(0).at("box");
	const int right = list.at("x").get<int>() + list.at("width").get<int>();
	for (const char* selector :
		{"#media-list listitem[value='0'] span.col-length", "#media-list listitem[value='0'] span.col-tempo",
			".media-columns span.col-length", ".media-columns span.col-tempo"})
	{
		const Json shown = f.elements(selector);
		REQUIRE(shown.size() == 1);
		const Json box = shown.at(0).at("box");
		CHECK(box.at("x").get<int>() + box.at("width").get<int>() <= right);
	}
}

TEST_CASE("the media rack's column titles scroll with the rows", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
	// All Available shows more columns than the rack's width holds.
	f.click("#media-columns");
	f.click("#media-columns-menu #media-columns-all");
	const auto box = [&f](const std::string& selector)
	{
		const Json shown = f.elements(selector);
		return shown.empty() ? Json() : shown.at(0).at("box");
	};
	const auto left = [&box](const std::string& selector) { return box(selector).at("x").get<int>(); };
	const auto right = [&box](const std::string& selector)
	{
		const Json shown = box(selector);
		return shown.at("x").get<int>() + shown.at("width").get<int>();
	};
	const std::string title = ".media-columns span.col-sampleRate";
	const std::string cell = "#media-list listitem[value='0'] span.col-sampleRate";
	REQUIRE(f.app.waitUntil([&box, &title, &cell] { return !box(title).is_null() && !box(cell).is_null(); }));
	// The title stands above its value, and both are past the list's right edge until the rows scroll.
	const Json list = f.elements("#media-list").at(0).at("box");
	const int listRight = list.at("x").get<int>() + list.at("width").get<int>();
	REQUIRE(left(title) == left(cell));
	REQUIRE(right(cell) > listRight);
	const int titleBefore = left(title);
	const int cellBefore = left(cell);

	// The wheel takes the rows sideways, and the titles go with them, so that the column comes into view.
	f.app.ui().wheel(std::nullopt, {"#media-list", 0, std::nullopt}, 10.0F, 0.0F);
	REQUIRE(f.app.waitUntil([&] { return right(cell) <= listRight; }));
	REQUIRE(f.app.waitUntil([&] { return left(cell) == left(title); }));
	CHECK(left(cell) < cellBefore);
	CHECK(left(title) < titleBefore);
}

TEST_CASE("the media rack shows a number attribute's decimals and no file flag in a user attribute's place", "[ui]")
{
	Fixture f;
	// A video file, whose library entry has a flag of its own, and a user attribute that is called by the flag's name.
	writeAudio(f.loops / "Clip.wav", 48000);
	fs::rename(f.loops / "Clip.wav", f.loops / "Clip.mov");
	f.addFavorite();
	REQUIRE(f.app.call("mediaLibrary.addUserAttribute", {{"name", "Level"}, {"type", "number"}}).contains("attribute"));
	REQUIRE(f.app.call("mediaLibrary.addUserAttribute", {{"name", "movie"}, {"type", "text"}}).contains("attribute"));
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Bass.wav")}}, {"user", {{"Level", 3.5}, {"movie", "take one"}}}});
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json files = f.app.call("mediaLibrary.browse", {{"folder", f.loops.u8string()}}).at("files");
			return std::any_of(files.begin(), files.end(), [](const Json& file)
				{ return file.value("type", std::string()) == "video" && file.contains("movie"); });
		}));
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Clip.mov", "Drums.wav", "Groove.mid"}));

	// A number attribute keeps its decimals, which its column shows as they are.
	f.click("#media-columns");
	REQUIRE(f.wait("#media-columns-menu"));
	f.click("#media-columns-menu menuitem[media-column=Level]");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json level = f.elements("#media-list listitem[value='1'] span[column='Level']");
			return !level.empty() && level.at(0).at("text") == "3.5";
		}));
	// A file's flag is no attribute of the library: the user's own value shows, and a file without one shows nothing,
	// where the flag would say No.
	f.click("#media-columns");
	f.click("#media-columns-menu menuitem[media-column=movie]");
	REQUIRE(
		f.app.waitUntil([&f] { return !f.elements("#media-list listitem[value='2'] span[column='movie']").empty(); }));
	CHECK(f.elements("#media-list listitem[value='1'] span[column='movie']").at(0).at("text") == "take one");
	CHECK(f.elements("#media-list listitem[value='2'] span[column='movie']").at(0).value("text", "").empty());
}

TEST_CASE("the media rack's column, settings and shuffle buttons show on the pages that have file columns", "[ui]")
{
	Fixture f;
	f.addFavorite();
	// Home, Instruments, Effects and the preset pages list no files of the library: nothing to set up there, and
	// nothing to shuffle either.
	CHECK(f.elements("#media-columns").empty());
	CHECK(f.elements("#media-settings").empty());
	CHECK(f.elements("#media-shuffle").empty());
	CHECK(f.elements("#media-columns-head").empty());
	for (const char* page : {"instruments", "effects", "trackPresets"})
	{
		const std::string name = page;
		f.page(name);
		REQUIRE(f.app.waitUntil([&f, &name] { return !f.elements("#media-rack.page-" + name).empty(); }));
		CHECK(f.elements("#media-columns").empty());
		CHECK(f.elements("#media-settings").empty());
		CHECK(f.elements("#media-shuffle").empty());
		CHECK(f.elements("#media-columns-head").empty());
		f.click("#media-home");
		REQUIRE(f.wait("#media-tile-library"));
	}

	// Loops & Samples sets the columns up, and so does the File Browser.
	f.openFavorite();
	CHECK(!f.elements("#media-columns").empty());
	CHECK(!f.elements("#media-settings").empty());
	CHECK(!f.elements("#media-shuffle").empty());
	CHECK(!f.elements("#media-columns-head").empty());
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#media-rack.page-browser").empty(); }));
	CHECK(!f.elements("#media-columns").empty());
	CHECK(!f.elements("#media-settings").empty());
	CHECK(!f.elements("#media-shuffle").empty());
	CHECK(!f.elements("#media-columns-head").empty());
}

TEST_CASE("a change in the library keeps the rows of the pages that don't list it", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.page("instruments");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	const std::string first = f.rows().front();
	// The rack asks the library for its attributes when the library changes, which a file's new attributes do: the
	// test counts the rack's own questions, since only the answer to one of them shows the change to the page.
	const auto asks = std::make_shared<std::atomic<int>>(0);
	f.app.engine().setCommandRanHook(
		[asks](const std::string& command)
		{
			if (command == "mediaLibrary.get")
				++*asks;
		});
	// The mouse goes down on a row, as it does for a drag or a double click, and another client changes the library
	// meanwhile, as the end of a scan does.
	f.app.ui().press(std::nullopt, {f.row(first), 0, std::nullopt}, ui::MouseButton::Left);
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"comment", "note"}}}});
	REQUIRE(f.app.waitUntil([&asks] { return asks->load() > 0; }));
	// Its answer comes in a step of its own, and the page has seen the change only once it is in.
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().binding().waiting() == 0; }));
	f.app.engine().setCommandRanHook({});
	// The rows are the ones the press went down on: they keep what is under way, which the row under the mouse shows.
	const auto pressed = [&f]
	{
		for (const char* selector : {"#media-list listitem", "#media-list listitem span"})
			for (const Json& shown : f.elements(selector))
				for (const Json& state : shown.value("pseudoClasses", Json::array()))
					if (state == "active")
						return true;
		return false;
	};
	CHECK(pressed());
	f.app.ui().release(std::nullopt, {f.row(first), 0, std::nullopt}, ui::MouseButton::Left);
}

TEST_CASE("the media rack's rating filter leaves the files rated at least that many stars", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"rating", 4}}}});
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Drums.wav")}}, {"attributes", {{"rating", 2}}}});
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// Three stars or more leave the one file that has them (p. 781).
	f.click("#media-rating");
	for (int i = 0; i < 3; ++i)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#media-rating");
	CHECK(f.shows({"Bass.wav"}));

	// Reset Filter clears it with the other filters.
	f.click("#media-filter-reset");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// Five stars leave none of them.
	f.click("#media-rating");
	for (int i = 0; i < 5; ++i)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#media-rating");
	CHECK(f.app.waitUntil([&f] { return f.rows().empty(); }));
	CHECK(f.message() == "0 files");
}

TEST_CASE("the media rack's settings show the file extensions or leave them out", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaSettings"}}).at("value"); };
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// Show File Extensions in Results List (p. 807) is on at first, and goes off from the rack's settings.
	f.click("#media-settings");
	REQUIRE(f.wait("#media-settings-menu"));
	f.click("#media-settings-menu menuitem[media-setting=showExtensions]");
	REQUIRE(f.app.waitUntil([&] { return setting().value("showExtensions", true) == false; }));
	CHECK(f.shows({"Bass", "Drums", "Groove", "Snare"}));

	f.click("#media-settings");
	f.click("#media-settings-menu menuitem[media-setting=showExtensions]");
	REQUIRE(f.app.waitUntil([&] { return setting().value("showExtensions", false); }));
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
}

TEST_CASE("the media rack shuffles its results and shows them in the library's order again", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	const Names sorted{"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"};
	REQUIRE(f.shows(sorted));
	// The same files in another order, and another one each time it goes on again (reference manual p. 779).
	const auto shuffled = [&f, &sorted]
	{
		const Names shown = f.rows();
		Names folded = shown;
		std::sort(folded.begin(), folded.end());
		return folded == sorted && shown != sorted;
	};
	// A row that is selected is the same row once the others are in another order, so that Delete and Insert into
	// Project act on the file that the user chose.
	f.click(f.row("Bass.wav"));
	f.click("#media-shuffle");
	REQUIRE(f.app.waitUntil(shuffled));
	const Json chosen = f.elements("#media-list listitem.selected span.name");
	REQUIRE(chosen.size() == 1);
	CHECK(chosen[0].at("text") == "Bass.wav");
	// Off again, the order is the library's.
	f.click("#media-shuffle");
	CHECK(f.shows(sorted));
	f.click("#media-shuffle");
	CHECK(f.app.waitUntil(shuffled));
}

TEST_CASE("the media rack deletes only what it may, and the question says why a file of the open project stays", "[ui]")
{
	Fixture f;
	f.addFavorite();
	// A file that the open project plays stays: the engine opens audio files so that they can be deleted while they
	// play, so deleting one would take the project's audio away for good (p. 779).
	f.app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	f.openFavorite();
	f.click(f.row("Bass.wav"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return !f.project().at("media").empty(); }));
	CHECK(f.project().at("media").at(0).at("path") == f.path("Bass.wav"));
	const Json refused = f.app.call("mediaLibrary.deleteFiles", {{"files", Json::array({f.path("Bass.wav")})}});
	CHECK(refused.at("deleted").empty());
	CHECK(refused.at("failed") == Json::array({f.path("Bass.wav")}));
	CHECK(refused.at("used") == Json::array({f.path("Bass.wav")}));
	CHECK(fs::exists(fs::u8path(f.path("Bass.wav"))));

	// The question says which file it is and that the project uses it, and every other file goes as it did.
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	f.click("#media-delete");
	REQUIRE(f.wait("#media-delete-dialog"));
	f.click("#media-delete-ok");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.elements("#media-delete-message").at(0).at("text").get<std::string>().find("uses these files") !=
				std::string::npos;
		}));
	CHECK(fs::exists(fs::u8path(f.path("Bass.wav"))));
	CHECK(f.app.call("mediaLibrary.get").at("files") == 4);
	f.click("#media-delete-cancel");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-delete-dialog").empty(); }));
	CHECK(fs::exists(fs::u8path(f.path("Bass.wav"))));
}

TEST_CASE("the media rack's file browser drops a file that it deleted in a folder that it doesn't scan", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("mediaLibrary.removeFolder", {{"folder", f.loops.u8string()}});
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	// The library doesn't know the file, as its folder isn't scanned, and the deletion says so all the same: the row
	// goes (p. 779).
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	f.click("#media-delete");
	REQUIRE(f.wait("#media-delete-dialog"));
	f.click("#media-delete-ok");
	REQUIRE(f.app.waitUntil([&f] { return !fs::exists(fs::u8path(f.path("Bass.wav"))); }));
	REQUIRE(f.shows({"deep", "Drums.wav", "Groove.mid"}));
}

TEST_CASE("the media rack shows the selected file in the file manager", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	// What the app shows a file in its folder with, which the start screen uses: the test catches it.
	std::vector<fs::path> revealed;
	f.app.appUi().revealWith([&revealed](const fs::path& file) { revealed.push_back(file); });
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	f.click("#media-show-in-folder");
	REQUIRE(revealed.size() == 1);
	CHECK(revealed.front() == fs::u8path(f.path("Bass.wav")));
	// A folder has no file to show, so its row leaves that item switched off.
	f.page("browser");
	// The favorites come first, then the drives (p. 776).
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "My Loops"; }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click(f.row("deep"), 1, ui::MouseButton::Right);
	REQUIRE(f.wait("#media-list-menu"));
	CHECK(f.elements("#media-show-in-folder")[0].at("attributes").contains("disabled"));
	CHECK(revealed.size() == 1);
}

TEST_CASE("the media rack deletes the files it is asked to from the disk and the library", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	f.click("#media-delete");
	REQUIRE(f.wait("#media-delete-dialog"));
	// The question names the file, and Cancel keeps it.
	CHECK(f.elements("#media-delete-names").at(0).at("text") == "Bass.wav");
	f.click("#media-delete-cancel");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-delete-dialog").empty(); }));
	CHECK(fs::exists(fs::u8path(f.path("Bass.wav"))));

	// OK deletes it for good (reference manual p. 779): from the disk and from the library, with its attributes.
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"style", "Funk"}}}});
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	f.click("#media-delete");
	REQUIRE(f.wait("#media-delete-dialog"));
	f.click("#media-delete-ok");
	REQUIRE(f.app.waitUntil([&f] { return !fs::exists(fs::u8path(f.path("Bass.wav"))); }));
	CHECK(f.app.waitUntil([&f] { return f.elements("#media-delete-dialog").empty(); }));
	CHECK(f.shows({"Drums.wav", "Groove.mid", "Snare.wav"}));
	CHECK(f.app.call("mediaLibrary.get").at("files") == 3);
	CHECK(f.app.call("mediaLibrary.search", {{"text", "bass"}}).at("total") == 0);
	CHECK(f.app.call("mediaLibrary.search", {{"text", "funk"}}).at("total") == 0);
}

TEST_CASE("the media rack edits a text value in its results list when Allow Editing is on", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaSettings"}}).at("value"); };
	const auto style = [&f]
	{ return f.app.call("mediaLibrary.search", {{"text", "bass"}}).at("files").at(0).at("attributes"); };
	// One column next to the name at a time, so that the cell that is typed in stays within the rack's width (Set up
	// Result Columns, p. 778).
	const auto columns = [&f](const Json& shown)
	{ f.app.call("settings.set", {{"key", "ui.mediaColumns"}, {"value", Json{{"all", shown}}}}); };

	// Without Allow Editing in Results List, the values are read-only (p. 807).
	columns({{"length", false}, {"style", true}, {"tempo", false}});
	REQUIRE(f.wait(".media-columns span.col-style"));
	CHECK(f.elements("#media-list listitem[value='0'] span.col-style[media-attribute]").empty());
	f.click("#media-settings");
	REQUIRE(f.wait("#media-settings-menu"));
	f.click("#media-settings-menu menuitem[media-setting=allowEditing]");
	REQUIRE(f.app.waitUntil([&] { return setting().value("allowEditing", false); }));
	REQUIRE(f.wait("#media-list listitem[value='0'] span.col-style[media-attribute]"));

	// A double click types the value instead of inserting the file, and Enter sends it: the field reports every
	// keystroke, and only Enter sends what it holds.
	f.click("#media-list listitem[value='0'] span.col-style", 2);
	REQUIRE(f.wait("#media-list listitem[value='0'] span.col-style input.media-cell-edit"));
	for (const char* letter : {"F", "u", "n", "k"})
	{
		f.app.ui().text(std::nullopt, letter);
		CHECK(style().value("style", std::string()).empty());
	}
	CHECK_FALSE(f.elements("#media-list listitem[value='0'] span.col-style input.media-cell-edit").empty());
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&] { return style().value("style", std::string()) == "Funk"; }));
	CHECK(f.app.call("project.get").at("tracks").empty());
	REQUIRE(f.app.waitUntil(
		[&f] { return f.elements("#media-list listitem[value='0'] span.col-style").at(0).at("text") == "Funk"; }));
}

TEST_CASE("the media rack edits a number in its results list when Allow Editing is on", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.app.call("settings.set", {{"key", "ui.mediaSettings"}, {"value", {{"allowEditing", true}}}});
	f.app.call(
		"settings.set", {{"key", "ui.mediaColumns"}, {"value", {{"all", {{"length", false}, {"tempo", true}}}}}});
	REQUIRE(f.wait(".media-columns span.col-tempo"));
	REQUIRE(f.wait("#media-list listitem[value='1'] span.col-tempo[media-attribute]"));

	const auto tempo = [&f]
	{
		return f.app.call("mediaLibrary.search", {{"text", "drums"}})
			.at("files")
			.at(0)
			.at("attributes")
			.value("tempo", 0.0);
	};
	const std::string field = "#media-list listitem[value='1'] span.col-tempo input.media-cell-edit";

	// Text after the number isn't a number, and it isn't ignored either: the value stays as it was.
	f.click("#media-list listitem[value='1'] span.col-tempo", 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "120,5");
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "Enter a number."; }));
	CHECK(tempo() == 0.0);
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-list listitem[value='1'] span.col-tempo").size() == 1; }));

	// A number's value: the tempo of a file that has none, with the precision it was typed with, and the column shows
	// it with its unit.
	f.click("#media-list listitem[value='1'] span.col-tempo", 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "97.3");
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&] { return tempo() == 97.3; }));
	REQUIRE(f.app.waitUntil(
		[&f] { return f.elements("#media-list listitem[value='1'] span.col-tempo").at(0).at("text") == "97.3 BPM"; }));
	// Typed again, the field shows the number as it is, not as a single precision float would.
	f.click("#media-list listitem[value='1'] span.col-tempo", 2);
	REQUIRE(f.wait(field));
	CHECK(f.elements(field).at(0).at("attributes").value("value", std::string()) == "97.3");
}

TEST_CASE("the media rack lets the values of a user attribute be typed in its results list", "[ui]")
{
	Fixture f;
	f.addFavorite();
	// The user's own attribute, whose values are yes and no (p. 800).
	f.app.call("mediaLibrary.addUserAttribute", {{"name", "Loop"}, {"type", "boolean"}});
	f.openFavorite();
	f.app.call("settings.set", {{"key", "ui.mediaSettings"}, {"value", {{"allowEditing", true}}}});
	// Only the user attribute's column beside the name, so that its cell fits the rack's width and is clicked.
	f.app.call("settings.set",
		{{"key", "ui.mediaColumns"}, {"value", {{"all", {{"length", false}, {"tempo", false}, {"Loop", true}}}}}});
	REQUIRE(f.wait(".media-columns span[column='Loop']"));
	// The columns that the set leaves out go, so that the cell fits the rack's width.
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-list listitem[value='0'] span.col-tempo").empty(); }));
	// The user's own values are theirs to type, as those of the library's own attributes are (p. 807).
	const std::string cell = "#media-list listitem[value='0'] span[column='Loop']";
	REQUIRE(f.wait(cell + "[media-attribute]"));
	const auto loop = [&f]
	{
		return f.app.call("mediaLibrary.search", {{"text", "bass"}})
			.at("files")
			.at(0)
			.at("attributes")
			.value("Loop", Json());
	};

	// The file has No, so the cell has the text that its field shows, and a value that isn't yes or no stays as it is:
	// the message line says what the attribute takes.
	f.app.call(
		"mediaLibrary.setAttributes", {{"files", Json::array({f.path("Bass.wav")})}, {"user", {{"Loop", false}}}});
	REQUIRE(f.app.waitUntil([&] { return loop() == false; }));
	// The cell shows No, so that the double click on it reaches its text.
	REQUIRE(f.app.waitUntil(
		[&f, &cell] { return !f.elements(cell).empty() && f.elements(cell).at(0).at("text") == "No"; }));
	const std::string field = cell + " input.media-cell-edit";
	f.click(cell, 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "maybe");
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "Enter Yes or No."; }));
	CHECK(loop() == false);

	// Yes, in either case, is the value that it takes, and the column shows Yes.
	REQUIRE(f.app.waitUntil([&f, &cell] { return f.elements(cell).size() == 1; }));
	f.click(cell, 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "yes");
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&] { return loop() == true; }));
	REQUIRE(f.app.waitUntil([&f, &cell] { return f.elements(cell).at(0).at("text") == "Yes"; }));
}

TEST_CASE(
	"the media rack ends the edit of a value with Escape, a click elsewhere or a double click in its field", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.app.call("settings.set", {{"key", "ui.mediaSettings"}, {"value", {{"allowEditing", true}}}});
	f.app.call(
		"settings.set", {{"key", "ui.mediaColumns"}, {"value", {{"all", {{"length", false}, {"style", true}}}}}});
	REQUIRE(f.wait(".media-columns span.col-style"));
	const std::string cell = "#media-list listitem[value='0'] span.col-style";
	const std::string field = cell + " input.media-cell-edit";
	const auto style = [&f]
	{
		return f.app.call("mediaLibrary.search", {{"text", "bass"}})
			.at("files")
			.at(0)
			.at("attributes")
			.value("style", std::string());
	};

	// A double click in the field selects a word there: it ends neither the edit nor opens the row's file (p. 807).
	f.click(cell, 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "Funk");
	f.click(field, 2);
	CHECK_FALSE(f.elements(field).empty());
	CHECK(f.project().at("tracks").empty());
	CHECK(style().empty());

	// Escape takes the value back.
	f.app.ui().key(std::nullopt, "Escape");
	REQUIRE(f.app.waitUntil([&f, &field] { return f.elements(field).empty(); }));
	CHECK(style().empty());
	CHECK(f.elements(cell).at(0).value("text", std::string()).empty());

	// Leaving the field for another row sends what it holds. The focus stays on that row, so the key that follows uses
	// nothing that is gone: the rows went, the element that the click focused took them with it.
	f.click(cell, 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "Funk");
	f.click(f.row("Drums.wav"));
	REQUIRE(f.app.waitUntil([&] { return style() == "Funk"; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().key(std::nullopt, "Down");
	CHECK(f.project().at("tracks").empty());

	// The same with a click into the search field, which keeps the focus and what is typed in it.
	f.click(cell, 2);
	REQUIRE(f.wait(field));
	f.app.ui().text(std::nullopt, "Soul");
	f.click("#media-search");
	f.app.ui().text(std::nullopt, "bass");
	REQUIRE(f.app.waitUntil([&] { return style() == "Soul"; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().key(std::nullopt, "Escape"); // the search field takes it
	CHECK(f.project().at("tracks").empty());
	CHECK(f.shows({"Bass.wav"}));
}

TEST_CASE("a scan that moves the rows keeps the value that is typed with its file", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.app.call("settings.set", {{"key", "ui.mediaSettings"}, {"value", {{"allowEditing", true}}}});
	f.app.call(
		"settings.set", {{"key", "ui.mediaColumns"}, {"value", {{"all", {{"length", false}, {"style", true}}}}}});
	REQUIRE(f.wait(".media-columns span.col-style"));
	const auto styleOf = [&f](const std::string& text)
	{
		return f.app.call("mediaLibrary.search", {{"text", text}})
			.at("files")
			.at(0)
			.at("attributes")
			.value("style", std::string());
	};

	// The field of Bass.wav's value, which a file that sorts before it moves down.
	f.click("#media-list listitem[value='0'] span.col-style", 2);
	REQUIRE(f.wait("#media-list listitem[value='0'] span.col-style input.media-cell-edit"));
	f.app.ui().text(std::nullopt, "Funk");
	writeAudio(f.loops / "Aaa.wav", 480);
	f.addFavorite(); // scans the folder again, and the new file comes before the others
	REQUIRE(f.shows({"Aaa.wav", "Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// The field is open still, on the row that Bass.wav has now, with what was typed, and nothing was sent meanwhile:
	// no file has a style, neither the one that the field was typed in nor the one that took its row (p. 807).
	const std::string field = "#media-list listitem[value='1'] span.col-style input.media-cell-edit";
	REQUIRE(f.wait(field));
	CHECK(f.elements(field).at(0).at("attributes").value("value", std::string()) == "Funk");
	CHECK(styleOf("aaa").empty());
	CHECK(styleOf("bass").empty());

	// Enter sends it to the file that it belongs to.
	f.app.ui().key(std::nullopt, "Return");
	REQUIRE(f.app.waitUntil([&] { return styleOf("bass") == "Funk"; }));
	CHECK(styleOf("aaa").empty());
}

TEST_CASE("the media rack edits the attributes of the selected files", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Bass.wav")}}, {"attributes", {{"category", "Bass"}, {"comment", "old"}}}});
	// A style is a name of the dialog's own attributes too, where this one would hide it.
	const std::string style = "display: none";
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Bass.wav"), f.path("Drums.wav")}}, {"attributes", {{"style", style}}}});
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Drums.wav")}}, {"attributes", {{"category", "Drums"}, {"comment", "old"}}}});
	// The user's own attributes have rows of their own in the dialog (reference manual p. 800).
	f.app.call("mediaLibrary.addUserAttribute", {{"name", "Mood"}, {"type", "text"}});
	f.app.call("mediaLibrary.addUserAttribute", {{"name", "Loop"}, {"type", "boolean"}});
	// A name is any text, a colon and a comma too, which the dialog keeps whole; the files don't share this one.
	const std::string named = "BPM: source, take";
	f.app.call("mediaLibrary.addUserAttribute", {{"name", named}, {"type", "text"}});
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"user", {{named, "slow"}}}});
	f.openFavorite();
	f.click(f.row("Bass.wav"));
	f.click(f.row("Drums.wav"), 1, ui::MouseButton::Left, {"ctrl"});
	f.click(f.row("Drums.wav"), 1, ui::MouseButton::Right);
	f.click("#media-edit-attributes");
	REQUIRE(f.wait("#media-attributes-dialog"));
	const auto value = [&f](const std::string& name)
	{ return f.elements("#media-attribute-" + name).at(0).at("attributes").value("value", ""); };
	CHECK(value("comment") == "old");
	CHECK(value("style") == style);
	CHECK(value("category").empty()); // the files' differ
	// A name of the user's own that the files don't share shows as different, and whole, with its colon and comma.
	REQUIRE(f.wait("#media-user-3"));
	CHECK(f.elements("#media-user-3").at(0).at("attributes").value("placeholder", "") == "(different)");
	// A text attribute is a field, a yes-and-no one a list.
	REQUIRE(f.wait("#media-user-1"));
	f.click("#media-user-1");
	f.app.ui().text(std::nullopt, "calm");
	f.click("#media-user-2");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#media-user-2");
	f.click("#media-user-3");
	f.app.ui().text(std::nullopt, "fast");
	f.click("#media-attribute-tempo");
	f.app.ui().text(std::nullopt, "fast");
	f.click("#media-attributes-save");
	CHECK(f.elements("#media-attributes-message")[0].at("text") == "The tempo must be a number.");
	f.click("#media-attribute-tempo", 2);
	f.app.ui().text(std::nullopt, "120.5");
	f.click("#media-attributes-save");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-attributes-dialog").empty(); }));
	const Json files = f.app.call("mediaLibrary.search", {{"text", "old"}}).at("files");
	REQUIRE(files.size() == 2);
	CHECK(files[0].at("attributes") ==
		Json{{"category", "Bass"}, {"comment", "old"}, {"style", style}, {"tempo", 120.5}, {"Mood", "calm"},
			{"Loop", true}, {named, "fast"}});
	CHECK(files[1].at("attributes") ==
		Json{{"category", "Drums"}, {"comment", "old"}, {"style", style}, {"tempo", 120.5}, {"Mood", "calm"},
			{"Loop", true}, {named, "fast"}});
	// The length and tempo columns show what the user gave the files (p. 778).
	CHECK(f.app.waitUntil(
		[&f]
		{
			const Json length = f.elements("#media-list listitem[value='1'] span.col-length");
			const Json tempo = f.elements("#media-list listitem[value='1'] span.col-tempo");
			return !length.empty() && !tempo.empty() && length[0].at("text") == "2 s" &&
				tempo[0].at("text") == "120.5 BPM";
		}));
}

TEST_CASE("the media rack's file browser shows the disk and scans folders", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("mediaLibrary.removeFolder", {{"folder", f.loops.u8string()}});
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	CHECK(f.rows().front() == "My Loops"); // the favorites come first
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	CHECK(f.elements("#media-scan.checked").empty());
	CHECK(f.elements("#media-list listitem.scanned").empty());
	f.click("#media-scan");
	CHECK(f.app.waitUntil([&f] { return f.app.call("mediaLibrary.get").at("files") == 4; }));
	CHECK(f.wait("#media-scan.checked"));
	CHECK(f.wait("#media-list listitem.scanned"));
	CHECK(f.elements("#media-scan:disabled").empty());

	// A folder inside a scanned one is scanned with it and can't be taken out alone.
	f.click(f.row("deep"));
	CHECK_FALSE(f.elements("#media-scan.checked:disabled").empty());
	f.app.ui().key(std::nullopt, "Enter");
	REQUIRE(f.shows({"Snare.wav"}));
	CHECK_FALSE(f.elements("#media-scan.checked:disabled").empty());
	f.click("#media-up");
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-scan");
	CHECK(f.app.waitUntil([&f] { return f.app.call("mediaLibrary.get").at("files") == 0; }));
	f.click(f.row("deep"));
	f.click("#media-add-favorite"); // the folder selected
	REQUIRE(f.wait("#media-favorite-dialog"));
	f.click("#media-favorite-ok"); // under its own name
	CHECK(f.app.waitUntil([&f] { return f.app.call("mediaLibrary.get").at("favorites").size() == 2; }));
}

TEST_CASE("the media rack goes forward again to where it went back from", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "My Loops"; }));
	// Forward has nowhere to go before the rack went back (reference manual pp. 765, 773).
	CHECK(f.elements("#media-forward:disabled").size() == 1);

	// A double click opens the favorite, and Back goes to the folders again.
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-back");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "My Loops"; }));
	CHECK(f.elements("#media-forward:disabled").empty());
	// Forward goes back to the folder that Back left, with the files it showed.
	f.click("#media-forward");
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	CHECK(f.elements("#media-forward:disabled").size() == 1);

	// Up is a step of its own, and Back and Forward walk it as they walk a folder that was opened.
	f.click("#media-up");
	REQUIRE(f.app.waitUntil([&f] { return f.rows() == Names{"loops"}; }));
	f.click("#media-back");
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-forward");
	REQUIRE(f.app.waitUntil([&f] { return f.rows() == Names{"loops"}; }));

	// Going somewhere from a place that Back reached drops what Forward would have shown: the way on from there is
	// the new place.
	f.click("#media-back");
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click(f.row("deep"), 2);
	REQUIRE(f.shows({"Snare.wav"}));
	CHECK(f.elements("#media-forward:disabled").size() == 1);
}

TEST_CASE("the media rack asks for a name before it adds a favorite", "[ui]")
{
	Fixture f;
	f.addFavorite();
	const fs::path extra = f.dir.path() / "extra";
	fs::create_directories(extra);
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "My Loops"; }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-up");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Names names = f.rows();
			return std::find(names.begin(), names.end(), "extra") != names.end();
		}));

	// The dialog asks for the name and starts with the folder's own, and Cancel adds nothing (p. 771).
	f.click(f.row("extra"));
	f.click("#media-add-favorite");
	REQUIRE(f.wait("#media-favorite-dialog"));
	CHECK(f.elements("#media-favorite-name").at(0).at("attributes").value("value", "") == "extra");
	f.click("#media-favorite-cancel");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-favorite-dialog").empty(); }));
	CHECK(f.app.call("mediaLibrary.get").at("favorites").size() == 1);

	// A favorite needs a name, and the dialog says so.
	f.click("#media-add-favorite");
	REQUIRE(f.wait("#media-favorite-dialog"));
	f.click("#media-favorite-name");
	f.app.ui().key(std::nullopt, "Ctrl+A");
	f.app.ui().key(std::nullopt, "Delete");
	f.click("#media-favorite-ok");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json message = f.elements("#media-favorite-message");
			return !message.empty() && message[0].value("text", "") == "Enter a name for the favorite.";
		}));
	CHECK(f.app.call("mediaLibrary.get").at("favorites").size() == 1);

	// A name of spaces only names nothing either, and OK keeps the dialog.
	f.click("#media-favorite-name");
	f.app.ui().text(std::nullopt, "   ");
	f.click("#media-favorite-ok");
	CHECK(f.elements("#media-favorite-dialog").size() == 1);
	CHECK(f.elements("#media-favorite-message").at(0).value("text", "") == "Enter a name for the favorite.");
	CHECK(f.app.call("mediaLibrary.get").at("favorites").size() == 1);

	// Under the name that the user gives it, OK adds it and the dialog goes.
	f.click("#media-favorite-name");
	f.app.ui().key(std::nullopt, "Ctrl+A");
	f.app.ui().text(std::nullopt, "All Loops");
	f.click("#media-favorite-ok");
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("mediaLibrary.get").at("favorites").size() == 2; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-favorite-dialog").empty(); }));
	const Json favorites = f.app.call("mediaLibrary.get").at("favorites");
	CHECK(std::any_of(favorites.begin(), favorites.end(), [&f](const Json& each)
		{ return each.at("name") == "All Loops" && each.at("folder") == (f.dir.path() / "extra").u8string(); }));
	// Its tile on the Favorites page has that name.
	f.page("favorites");
	CHECK(f.app.waitUntil(
		[&f]
		{
			const Json tiles = f.elements("button.media-tile.favorite");
			return std::any_of(
				tiles.begin(), tiles.end(), [](const Json& tile) { return tile.at("text") == "All Loops"; });
		}));
}

TEST_CASE("a folder's row in the media browser adds it to the favorites and reads it again", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "My Loops"; }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));

	// Add Favorite in a folder's context menu asks for the name as the toolbar's does (p. 771).
	f.click(f.row("deep"), 1, ui::MouseButton::Right);
	REQUIRE(f.wait("#media-list-menu"));
	CHECK(f.elements("#media-favorite-folder")[0].at("attributes").contains("disabled") == false);
	f.click("#media-favorite-folder");
	REQUIRE(f.wait("#media-favorite-dialog"));
	CHECK(f.elements("#media-favorite-name").at(0).at("attributes").value("value", "") == "deep");
	f.click("#media-favorite-cancel");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-favorite-dialog").empty(); }));

	// A file's row leaves both of the folder's items switched off.
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	REQUIRE(f.wait("#media-list-menu"));
	CHECK(f.elements("#media-favorite-folder")[0].at("attributes").contains("disabled"));
	CHECK(f.elements("#media-rescan-folder")[0].at("attributes").contains("disabled"));

	// Rescan Folder reads the folder again, as Refresh Views does (p. 777): a file that came while the library
	// didn't look shows in the results.
	writeAudio(f.loops / "deep" / "Tom.wav", 4800);
	f.click(f.row("deep"), 1, ui::MouseButton::Right);
	REQUIRE(f.wait("#media-list-menu"));
	f.click("#media-rescan-folder");
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("mediaLibrary.get").at("files") == 5; }));
	f.click(f.row("deep"), 2);
	REQUIRE(f.shows({"Snare.wav", "Tom.wav"}));

	// Refresh Views is for the folders that were scanned before, so Rescan Folder is off for a folder that no scan
	// covers, where it would add the folder to the library for good (p. 777).
	const fs::path loose = f.dir.path() / "loose";
	fs::create_directories(loose);
	f.click("#media-up");
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-up");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Names names = f.rows();
			return std::find(names.begin(), names.end(), "loose") != names.end();
		}));
	f.click(f.row("loose"), 1, ui::MouseButton::Right);
	REQUIRE(f.wait("#media-list-menu"));
	CHECK(f.elements("#media-favorite-folder")[0].at("attributes").contains("disabled") == false);
	CHECK(f.elements("#media-rescan-folder")[0].at("attributes").contains("disabled"));
}

TEST_CASE("the media browser leaves out the folders that no scan covers when its setting says so", "[ui]")
{
	Fixture f;
	// A folder beside the favorite's, which no scan covers.
	const fs::path loose = f.dir.path() / "loose";
	fs::create_directories(loose);
	writeAudio(loose / "Take.wav", 4800);
	f.addFavorite();
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	f.click("#media-up");
	const auto shown = [&f](const std::string& name)
	{
		const Names names = f.rows();
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	REQUIRE(f.app.waitUntil([&] { return shown("loose"); }));

	// Hide Folders That Are Not Scanned (p. 807) leaves out the folder that no scan covers, while the favorite's
	// stays.
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaSettings"}}).at("value"); };
	f.click("#media-settings");
	REQUIRE(f.wait("#media-settings-menu"));
	f.click("#media-settings-menu menuitem[media-setting=hideUnscannedFolders]");
	REQUIRE(f.app.waitUntil([&setting] { return setting().value("hideUnscannedFolders", false); }));
	CHECK(f.app.waitUntil([&] { return !shown("loose") && shown("loops"); }));

	// Off again, the folder is back.
	f.click("#media-settings");
	f.click("#media-settings-menu menuitem[media-setting=hideUnscannedFolders]");
	REQUIRE(f.app.waitUntil([&setting] { return setting().value("hideUnscannedFolders", true) == false; }));
	CHECK(f.app.waitUntil([&] { return shown("loose"); }));
}

TEST_CASE("the media browser keeps the folders around a scanned one when its setting hides the others", "[ui]")
{
	Fixture f;
	// A favorite two folders down, which no scan covers around it: those folders are the way to it (p. 807).
	const fs::path inner = f.dir.path() / "outer" / "inner";
	writeAudio(inner / "Stab.wav", 4800);
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaSettings"}}).at("value"); };
	const Json added = f.app.call("mediaLibrary.addFavorite", {{"folder", inner.u8string()}, {"name", "Inner"}});
	REQUIRE(f.app.waitUntil([&f, &added]
		{ return f.app.call("job.get", {{"job", added.at("job").at("id")}}).at("job").at("state") == "done"; }));
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty() && f.rows().front() == "Inner"; }));
	const auto shown = [&f](const std::string& name)
	{
		const Names names = f.rows();
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	f.click(f.row("Inner"), 2);
	REQUIRE(f.shows({"Stab.wav"}));
	f.click("#media-up");
	REQUIRE(f.shows({"inner"}));
	f.click("#media-up");
	REQUIRE(f.app.waitUntil([&] { return shown("loops") && shown("outer"); }));

	// Hide Folders That Are Not Scanned leaves out the folders that no scan covers, and with them the way to a
	// scanned folder that no favorite names (p. 807).
	f.click("#media-settings");
	REQUIRE(f.wait("#media-settings-menu"));
	f.click("#media-settings-menu menuitem[media-setting=hideUnscannedFolders]");
	REQUIRE(f.app.waitUntil([&setting] { return setting().value("hideUnscannedFolders", false); }));
	REQUIRE(f.app.waitUntil([&] { return !shown("loops") && shown("outer"); }));
	// The folders on the way stay, and the folder that is scanned is reached as before.
	f.click(f.row("outer"), 2);
	REQUIRE(f.shows({"inner"}));
	f.click(f.row("inner"), 2);
	REQUIRE(f.shows({"Stab.wav"}));
}

TEST_CASE("the media browser keeps Scan Unknown File Types as a setting of its own", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "4 files"; }));

	// Scan Unknown File Types (p. 807) is off at first, and Settings shows it.
	const auto setting = [&f] { return f.app.call("settings.get", {{"key", "ui.mediaSettings"}}).at("value"); };
	CHECK(setting().value("scanUnknownTypes", false) == false);
	f.click("#media-settings");
	REQUIRE(f.wait("#media-settings-menu"));
	f.click("#media-settings-menu menuitem[media-setting=scanUnknownTypes]");
	REQUIRE(f.app.waitUntil([&setting] { return setting().value("scanUnknownTypes", false); }));
	f.click("#media-settings");
	f.click("#media-settings-menu menuitem[media-setting=scanUnknownTypes]");
	REQUIRE(f.app.waitUntil([&setting] { return setting().value("scanUnknownTypes", true) == false; }));
}

TEST_CASE("the media rack says that a scan waits for the transport", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "4 files"; }));
	// A scan that starts while the transport plays waits for it, and the message line says so (p. 807).
	const std::string waiting = "Waiting for playback or recording to stop before scanning...";
	f.app.call("transport.play");
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("transport.get").at("playing") == true; }));
	f.app.call("mediaLibrary.scan");
	REQUIRE(f.app.waitUntil([&f, &waiting] { return f.message() == waiting; }));
	f.app.call("transport.stop");
	// Once it goes on, the message goes, and the results stay as the library has them.
	CHECK(f.app.waitUntil([&f, &waiting] { return f.message() != waiting; }));
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
}

TEST_CASE("the media rack's file browser finds files past those it shows", "[ui]")
{
	Fixture f;
	const fs::path many = f.dir.path() / "many";
	fs::create_directories(many);
	for (int i = 1000; i <= 1500; ++i)
		std::ofstream(many / (std::to_string(i) + ".wav")).close();
	f.app.call("mediaLibrary.addFavorite", {{"folder", many.u8string()}});
	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	f.click(f.row("many"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "500 of 501 files. Search or filter to see the others."; }));
	f.click("#media-search");
	f.app.ui().text(std::nullopt, "1500");
	CHECK(f.shows({"1500.wav"}));
}

TEST_CASE("the media rack says that it scans until the scan is over, also when it is cancelled", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "4 files"; }));
	test::HeldJob held(f.app.engine(), "mediaLibrary.scan");
	const Json started = f.app.call("mediaLibrary.scan");
	REQUIRE(held.waitUntilHeld());
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "Scanning for media files..."; }));
	f.app.call("job.cancel", {{"job", started.at("job").at("id")}});
	CHECK(held.release());
	CHECK(f.app.waitUntil([&f] { return f.message() == "4 files"; }));
}

TEST_CASE("the media rack previews audio files, by hand and once they are selected", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	CHECK_FALSE(f.elements("#media-play:disabled").empty());
	f.click(f.row("Groove.mid"));
	CHECK_FALSE(f.elements("#media-play:disabled").empty()); // no preview for MIDI files yet
	f.click("#media-loop");                                  // so that the preview goes on until it is stopped
	f.click(f.row("Drums.wav"));
	const auto started = [&f]
	{
		Names files;
		const Json previews = f.previews();
		for (const Json& preview : previews)
			files.push_back(preview.at("file").get<std::string>());
		return files;
	};
	CHECK(started().empty());
	f.click("#media-play");
	REQUIRE(f.wait("#media-play.checked"));
	CHECK(started() == Names{f.path("Drums.wav")});
	f.click("#media-play");
	CHECK(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	f.click(f.row("Drums.wav"));
	f.app.ui().key(std::nullopt, "Space");
	CHECK(f.wait("#media-play.checked"));

	// Loop is for the file that plays, whatever is selected meanwhile.
	f.click(f.row("Groove.mid"));
	const size_t before = started().size();
	f.click("#media-loop");
	REQUIRE(f.app.waitUntil([&] { return started().size() == before + 1; }));
	CHECK(started().back() == f.path("Drums.wav"));
	CHECK(f.previews().back().at("loop") == false);
	f.click("#media-loop");
	REQUIRE(f.app.waitUntil([&] { return started().size() == before + 2; }));
	CHECK(f.previews().back().at("loop") == true);

	f.click("#media-auto-play");
	f.click(f.row("Bass.wav"));
	CHECK(f.app.waitUntil([&] { return started().back() == f.path("Bass.wav"); }));
	CHECK(f.app.call("settings.get", {{"key", "ui.mediaPreview"}}).at("value") ==
		Json{{"loop", true}, {"autoPlay", true}, {"waitForPlay", false}, {"linkTempo", false}, {"speed", 1.0},
			{"transpose", 0.0}, {"level", 1.0}});

	// The level slider sets the level of the next preview.
	CHECK(f.previews().back().at("level") == 1.0);
	const Json slider = f.elements("#media-level").at(0).at("box");
	const auto x = static_cast<int>(slider.at("x").get<double>() + (slider.at("width").get<double>() / 4.0));
	const auto y = static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2.0));
	f.app.ui().drag(std::nullopt, {"#media-level", 0, std::nullopt}, {"", 0, ui::Point{x, y}});
	const auto level = [&f]
	{ return f.app.call("settings.get", {{"key", "ui.mediaPreview"}}).at("value").at("level").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(level() < 1.0);
	CHECK(level() > 0.0);
	f.click(f.row("Drums.wav"));
	REQUIRE(f.app.waitUntil([&] { return started().back() == f.path("Drums.wav"); }));
	CHECK(f.previews().back().at("level") == level());
	CHECK(f.project().at("media").empty());
}

TEST_CASE("the media previewer keeps quick changes while the events of older ones come in", "[ui]")
{
	// Holds the second settings.set of the previewer before its event and answer go out.
	struct Hold
	{
		std::atomic<int> sets = 0;
		std::promise<void> release;
		std::shared_future<void> released = release.get_future().share();
	};
	const auto hold = std::make_shared<Hold>();
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().binding().waiting() == 0; }));
	f.app.engine().setCommandRanHook(
		[hold](const std::string& command)
		{
			if (command == "settings.set" && ++hold->sets == 2)
				hold->released.wait_for(std::chrono::minutes(1));
		});
	// Without a step between them, so that the first change's event comes after the second change.
	f.app.ui().click(std::nullopt, {"#media-loop", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.ui().click(std::nullopt, {"#media-auto-play", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(f.app.waitUntil([&hold] { return hold->sets == 2; }));
	f.app.shell().step(std::chrono::milliseconds(0)); // brings the first change's event and answer
	CHECK(f.app.appUi().binding().waiting("settings.set") == 1);
	CHECK(f.elements("#media-loop[checked]").size() == 1);
	CHECK(f.elements("#media-auto-play[checked]").size() == 1);
	hold->release.set_value();
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().binding().waiting() == 0; }));
	f.app.engine().setCommandRanHook({});
	CHECK(f.elements("#media-auto-play[checked]").size() == 1);
	CHECK(f.app.call("settings.get", {{"key", "ui.mediaPreview"}}).at("value") ==
		Json{{"loop", true}, {"autoPlay", true}, {"waitForPlay", false}, {"linkTempo", false}, {"speed", 1.0},
			{"transpose", 0.0}, {"level", 1.0}});

	// A change from elsewhere shows once the previewer's own are answered.
	f.app.call("settings.set",
		{{"key", "ui.mediaPreview"},
			{"value",
				{{"loop", false}, {"autoPlay", true}, {"waitForPlay", false}, {"linkTempo", false}, {"speed", 1.0},
					{"transpose", 0.0}, {"level", 1.0}}}});
	CHECK(f.app.waitUntil([&f] { return f.elements("#media-loop[checked]").empty(); }));
}

TEST_CASE("media files go into the project with a double click and by drag and drop", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	const uint64_t track = f.addTrack("audio");
	f.openFavorite();
	f.click(f.row("Bass.wav"), 2); // a new track at the project cursor
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 1; }));
	CHECK(f.project().at("tracks").size() == 2);
	// A right click on a row that isn't selected selects it alone, for the menu.
	REQUIRE(f.elements("#media-list listitem.selected span.name")[0].at("text") == "Bass.wav");
	f.click(f.row("Groove.mid"), 1, ui::MouseButton::Right);
	const Json chosen = f.elements("#media-list listitem.selected span.name");
	REQUIRE(chosen.size() == 1);
	CHECK(chosen[0].at("text") == "Groove.mid");
	f.click("#media-insert");
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("midiParts").size() == 1; }));
	CHECK(f.project().at("audioEvents").size() == 1);

	f.drag("Drums.wav", f.lanes(80, 10));
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 2; }));
	const Json events = f.project().at("audioEvents");
	const auto dropped =
		std::find_if(events.begin(), events.end(), [&](const Json& event) { return event.at("track") == track; });
	REQUIRE(dropped != events.end());
	CHECK(dropped->at("position").get<int64_t>() > 0);
	// Let go over the rack itself, nothing happens.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.drag("Drums.wav", {f.row("Bass.wav"), 0, std::nullopt});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.call("history.get").at("steps").size() == steps);

	// Enter inserts all the files selected.
	f.click(f.row("Bass.wav"));
	f.click(f.row("Snare.wav"), 1, ui::MouseButton::Left, {"ctrl"});
	f.app.ui().key(std::nullopt, "Enter");
	CHECK(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 4; }));
}

TEST_CASE("media files tagged as drums or effects go into the project Independent", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Drums.wav"), (f.loops / "deep" / "Snare.wav").u8string()}},
			{"attributes", {{"category", "Drum&Percussion"}}}});
	f.openFavorite();

	f.click(f.row("Drums.wav"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 1; }));
	CHECK(f.project().at("audioEvents")[0].at("globalTranspose") == "independent");

	REQUIRE(f.app.waitUntil([&f] { return f.display.laneTracks().size() == 1; }));
	f.drag("Snare.wav", f.lanes(80, 10));
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 2; }));
	const Json withDrop = f.project();
	for (const Json& event : withDrop.at("audioEvents"))
		CHECK(event.at("globalTranspose") == "independent");

	// A file the library doesn't tag as drums or effects follows Global Transpose.
	f.click(f.row("Bass.wav"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 3; }));
	const Json all = f.project();
	bool follows = false;
	for (const Json& event : all.at("audioEvents"))
		follows = follows || event.at("globalTranspose") == "follow";
	CHECK(follows);
}

TEST_CASE("instruments and effects go into the project from the media rack", "[ui]")
{
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	f.page("instruments");
	REQUIRE(f.app.waitUntil([&f] { return !f.rows().empty(); }));
	const std::string instrument = f.rows().front();
	f.click(f.row(instrument), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.trackType(1) == "instrument"; }));
	CHECK(f.project().at("tracks")[1].at("name") == instrument);

	f.page("effects");
	REQUIRE(f.app.waitUntil([&] { return !f.rows().empty() && f.rows().front() != instrument; }));
	f.click("#media-search");
	f.app.ui().text(std::nullopt, "delay");
	REQUIRE(f.app.waitUntil([&f] { return f.rows().size() == 1; }));
	const std::string effect = f.rows().front();
	// Onto a track's lane it is an insert, onto the track list an effect track, in one undo step.
	f.drag(effect, f.lanes(80, 10));
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.drag(effect, {"#track-list", 0, std::nullopt});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json tracks = f.project().at("tracks");
			return tracks.size() == 3 && f.insertsOf(tracks[2].at("id").get<uint64_t>()).size() == 1;
		}));
	CHECK(f.trackType(2) == "effect");
	CHECK(f.app.call("history.get").at("steps").size() == steps + 1);
}

TEST_CASE("track presets add tracks or give a track their sound from the media rack", "[ui]")
{
	Fixture f;
	const uint64_t track = f.addTrack("audio");
	const auto volume = [&f](size_t index)
	{
		const Json project = f.project();
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == project.at("tracks").at(index).at("channel"))
				return channel.at("volume").get<double>();
		return 0.0;
	};
	const Json channel = f.project().at("tracks")[0].at("channel");
	f.app.call("channel.set", {{"channel", channel}, {"volume", -12.0}});
	f.app.call("track.savePreset", {{"tracks", {track}}, {"name", "Quiet"}});
	f.app.call("channel.set", {{"channel", channel}, {"volume", 0.0}});
	f.page("trackPresets");
	REQUIRE(f.shows({"Quiet"}));
	f.drag("Quiet", f.lanes(80, 10));
	CHECK(f.app.waitUntil([&] { return volume(0) == -12.0; }));
	CHECK(f.project().at("tracks").size() == 1);
	f.click(f.row("Quiet"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("tracks").size() == 2; }));
	CHECK(volume(1) == -12.0);
}

TEST_CASE("F5 shows the media rack in a window of its own, from which files drag into the project", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	const uint64_t track = f.addTrack("audio");
	f.app.ui().key(f.app.main().id(), "F5");
	const auto window = [&f]
	{
		const ui::Window* found = f.app.appUi().docking().windowOf("media");
		return found == nullptr ? ui::WindowId{0} : found->id();
	};
	REQUIRE(f.app.waitUntil([&] { return window() != 0 && !f.elements("#media-tile-library", window()).empty(); }));
	f.app.ui().click(window(), {"#media-tile-library", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#media-list listitem", window()).size() == 4; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json box = f.app.ui().dom(f.app.main().id(), "event-lanes.events", 0).at("elements").at(0).at("box");
	f.app.dragAcross(window(), {"#media-list listitem[value='0'] span.name", 0, std::nullopt}, f.app.main().id(),
		{box.at("x").get<int>() + 80, box.at("y").get<int>() + 10});
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("audioEvents").size() == 1; }));
	CHECK(f.project().at("audioEvents")[0].at("track") == track);

	f.app.keys().run("window.mediaRack", Json::object(), f.app.main(), nullptr);
	CHECK(f.app.waitUntil([&] { return window() == 0 && !f.elements("#media-tile-library").empty(); }));
}

TEST_CASE("the media rack and its attributes dialog are translated in pseudo mode", "[ui]")
{
	Fixture f(true);
	f.addFavorite();
	const auto audit = [&f](const std::string& selector)
	{
		INFO(selector);
		const Json tree = f.app.ui().dom(std::nullopt, selector, 20).at("elements");
		REQUIRE(tree.size() == 1);
		INFO(tree.dump(1));
		CHECK(test::translatedTree(tree[0]));
	};
	audit("#media-rack");
	for (const char* page :
		{"library", "favorites", "browser", "instruments", "effects", "presets", "userPresets", "trackPresets"})
	{
		INFO(page);
		f.page(page);
		f.app.shell().step(std::chrono::milliseconds(0));
		audit("#media-rack");
	}
	f.openFavorite();
	audit("#media-rack");
	f.click(f.row("Bass.wav"));
	f.click(f.row("Bass.wav"), 1, ui::MouseButton::Right);
	audit("#media-list-menu");
	f.click("#media-edit-attributes");
	REQUIRE(f.wait("#media-attributes-dialog"));
	audit("#media-attributes-dialog");
}

TEST_CASE("the media rack's previewer draws the waveform, selects a range and previews it with its options", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.click(f.row("Drums.wav"));
	// The waveform of the selected file is drawn (96000 frames).
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "96000";
		}));
	const Json box = f.elements("#media-wave").at(0).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>();
	const int w = box.at("width").get<int>();
	const int h = box.at("height").get<int>();
	// A drag over the middle of the waveform selects a range (p. 785).
	f.app.ui().drag(
		std::nullopt, {"", 0, ui::Point{x + (w / 4), y + (h / 2)}}, {"", 0, ui::Point{x + ((3 * w) / 4), y + (h / 2)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.elements("#media-selection.shown").empty());
	f.click("#media-play");
	REQUIRE(f.wait("#media-play.checked"));
	REQUIRE(f.app.waitUntil([&f] { return !f.previews().empty(); }));
	const int64_t tolerance = (96000 / w) + 2;
	const Json preview = f.previews().back();
	CHECK(preview.at("file") == f.path("Drums.wav"));
	CHECK(std::abs(preview.at("position").get<int64_t>() - 24000) <= tolerance);
	CHECK(std::abs(preview.at("end").get<int64_t>() - 72000) <= tolerance);
	f.click("#media-play"); // stops
	CHECK(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));

	// Half and double speed, transpose and Link to Project Tempo go with the next preview (pp. 784-785).
	const auto nextPreview = [&f]
	{
		if (!f.elements("#media-play.checked").empty())
		{
			f.click("#media-play");
			f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); });
		}
		const size_t before = f.previews().size();
		f.click("#media-play");
		REQUIRE(f.app.waitUntil([&f, before] { return f.previews().size() > before; }));
		return f.previews().back();
	};
	f.click(f.row("Bass.wav"));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "48000";
		}));
	const auto typeValue = [&](const char* selector, const char* value)
	{
		f.click(selector, 2);
		f.app.ui().key(std::nullopt, "Mod+A");
		f.app.ui().text(std::nullopt, value);
		f.app.ui().key(std::nullopt, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	f.click("#media-half");
	const Json half = nextPreview();
	CHECK(half.at("speed") == 0.5);
	CHECK(half.at("keepPitch") == true); // Half Speed keeps the pitch (p. 785)
	f.click("#media-half");
	f.click("#media-double");
	const Json doubleSpeed = nextPreview();
	CHECK(doubleSpeed.at("speed") == 2.0);
	CHECK(doubleSpeed.at("keepPitch") == true);
	f.click("#media-double");
	typeValue("#media-transpose", "3");
	CHECK(nextPreview().at("transpose") == 3.0);
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"tempo", 90.0}}}});
	f.click("#media-link-tempo");
	const Json linked = nextPreview();
	CHECK(linked.at("linkTempo") == true);
	CHECK(linked.at("fileTempo") == 90.0);
	CHECK(linked.at("position") == 0); // no selection range with Link to Project Tempo
	REQUIRE(f.wait("#media-play.checked"));
	f.click("#media-play"); // stop the linked preview
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	f.click("#media-link-tempo"); // off
	// A file without a tempo of its own stretches from the project's tempo, which stretches nothing.
	f.click(f.row("Drums.wav"));
	f.click("#media-link-tempo"); // on
	const size_t untaggedBefore = f.previews().size();
	f.click("#media-play");
	REQUIRE(f.app.waitUntil([&f, untaggedBefore] { return f.previews().size() > untaggedBefore; }));
	const Json untagged = f.previews().back();
	CHECK(untagged.at("file") == f.path("Drums.wav"));
	CHECK(untagged.at("linkTempo") == true);
	CHECK(!untagged.contains("fileTempo")); // the engine uses the project tempo at the cursor
	REQUIRE(f.wait("#media-play.checked"));
	f.click("#media-play"); // stop the untagged preview
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	f.click("#media-link-tempo"); // off
	f.click(f.row("Bass.wav"));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "48000";
		}));

	// The level fader changes what already plays, without restarting it (p. 784).
	f.click("#media-play"); // start
	REQUIRE(f.wait("#media-play.checked"));
	const size_t started = f.previews().size();
	const Json slider = f.elements("#media-level").at(0).at("box");
	const auto sx = static_cast<int>(slider.at("x").get<double>() + (slider.at("width").get<double>() / 4.0));
	const auto sy = static_cast<int>(slider.at("y").get<double>() + (slider.at("height").get<double>() / 2.0));
	f.app.ui().drag(std::nullopt, {"#media-level", 0, std::nullopt}, {"", 0, ui::Point{sx, sy}});
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json log = f.app.call("engine.commandLog");
			return std::any_of(log.at("commands").begin(), log.at("commands").end(),
				[](const Json& entry) { return entry.at("command") == "audition.setLevel"; });
		}));
	CHECK(f.previews().size() == started); // no new audition.start: the level changed the playing one
	CHECK(f.app.call("settings.get", {{"key", "ui.mediaPreview"}}).at("value").at("level").get<double>() < 1.0);
	f.click("#media-play");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));

	// Wait for Project Play (p. 784): the transport's play starts the preview, its stop ends it, when playing
	// changes; a locate or the cycle and punch buttons leave it alone.
	f.click("#media-wait");
	CHECK(f.elements("#media-wait[checked]").size() == 1);
	f.click("#media-play"); // a preview started by hand while the project stands
	REQUIRE(f.wait("#media-play.checked"));
	f.app.call("transport.locate", {{"position", 4800}});
	f.app.call("transport.set", {{"returnToStart", true}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.waitUntil([&f] { return !f.elements("#media-play.checked").empty(); }));
	f.click("#media-play"); // stop it
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	const size_t before = f.previews().size();
	f.app.call("transport.play");
	REQUIRE(f.app.waitUntil([&f, before] { return f.previews().size() > before; }));
	CHECK(f.previews().back().at("file") == f.path("Bass.wav"));
	REQUIRE(f.wait("#media-play.checked"));
	f.click("#media-play"); // stopped by hand while the project plays
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	const size_t stopped = f.previews().size();
	f.app.call("transport.locate", {{"position", 9600}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.waitUntil([&f, stopped] { return f.previews().size() == stopped; }));
	f.app.call("transport.stop");
	CHECK(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
	f.click("#media-wait");
	CHECK(f.app.call("settings.get", {{"key", "ui.mediaPreview"}}).at("value").at("waitForPlay") == false);
	f.app.call("transport.set", {{"returnToStart", false}});
}

TEST_CASE("the media rack's waveform selection handles work at any UI scale", "[ui]")
{
	const double scale = GENERATE(0.75, 1.5);
	CAPTURE(scale);
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.click(f.row("Drums.wav"));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "96000";
		}));
	const double ratioBefore = f.app.main().context().GetDensityIndependentPixelRatio();
	const double widthBefore = f.elements("#media-wave").at(0).at("box").at("width").get<double>();
	f.app.call("settings.set", {{"key", "ui.scale"}, {"value", scale}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.app.main().context().GetDensityIndependentPixelRatio() - (ratioBefore * scale)) < 0.01 &&
				std::abs(f.elements("#media-wave").at(0).at("box").at("width").get<double>() - widthBefore) > 1.0;
		}));
	const Json box = f.elements("#media-wave").at(0).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>();
	const int w = box.at("width").get<int>();
	const int h = box.at("height").get<int>();
	const auto range = [&]() -> std::pair<int64_t, int64_t>
	{
		const size_t before = f.previews().size();
		f.click("#media-play");
		REQUIRE(f.app.waitUntil([&f, before] { return f.previews().size() > before; }));
		REQUIRE(f.wait("#media-play.checked"));
		f.click("#media-play");
		REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));
		const Json preview = f.previews().back();
		return {preview.value("position", int64_t{0}), preview.value("end", int64_t{0})};
	};
	// Select the middle half; dragging its right handle to the middle keeps its left edge.
	f.app.ui().drag(
		std::nullopt, {"", 0, ui::Point{x + (w / 4), y + (h / 2)}}, {"", 0, ui::Point{x + ((3 * w) / 4), y + (h / 2)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE_FALSE(f.elements("#media-selection.shown").empty());
	f.app.ui().press(std::nullopt, {"", 0, ui::Point{x + ((3 * w) / 4), y + (h / 2)}}, ui::MouseButton::Left);
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{x + ((3 * w) / 5), y + (h / 2)}});
	f.app.ui().release(std::nullopt, {"", 0, ui::Point{x + ((3 * w) / 5), y + (h / 2)}}, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto [position, end] = range();
	const int64_t tolerance = ((96000 / std::max(w, 1)) * 2) + 20;
	CHECK(std::abs(position - 24000) <= tolerance);
	CHECK(std::abs(end - (57600)) <= tolerance);
}

TEST_CASE("a low media rack keeps a row of the results, the waveform and Play", "[ui]")
{
	// The project window of 1000 by 680 pixels is 453 dp tall at 150 %, which leaves the rack 337 dp of height in the
	// right zone's 240 dp of width: the controls above the results wrap into more rows than fit there, so they scroll
	// in what the results and the previewer leave, and a row of the results, the whole waveform and Play stay in
	// sight (media-rack.md).
	const double scale = 1.5;
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
	const double ratioBefore = f.app.main().context().GetDensityIndependentPixelRatio();
	f.app.call("settings.set", {{"key", "ui.scale"}, {"value", scale}});
	REQUIRE(f.app.waitUntil([&f, scale, ratioBefore]
		{ return std::abs(f.app.main().context().GetDensityIndependentPixelRatio() - (ratioBefore * scale)) < 0.01; }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// The border box of the element a selector matches, in the window's pixels.
	const auto box = [&f](const std::string& selector)
	{
		const Json shown = f.elements(selector);
		REQUIRE(!shown.empty());
		return shown.at(0).at("box");
	};
	const auto extent = [](const Json& box, const char* edge) { return box.at(edge).get<double>(); };
	const auto inside = [&extent](const Json& outer, const Json& inner)
	{
		return extent(inner, "x") >= extent(outer, "x") && extent(inner, "y") >= extent(outer, "y") &&
			extent(inner, "x") + extent(inner, "width") <= extent(outer, "x") + extent(outer, "width") &&
			extent(inner, "y") + extent(inner, "height") <= extent(outer, "y") + extent(outer, "height");
	};
	// The zone clips the rack to its box, so what lies outside it can't be reached with the mouse.
	const auto allInSight = [&](const std::string& page)
	{
		CAPTURE(page);
		const Json rack = box("#media-rack");
		const Json previewer = box(".media-previewer");
		CHECK(inside(rack, box("#media-columns-head")));
		CHECK(inside(rack, box("#media-list")));
		CHECK(inside(box("#media-list"), box("#media-list listitem[value='0']")));
		CHECK(inside(previewer, box("#media-wave")));
		CHECK(inside(rack, previewer));
		CHECK(inside(rack, box("#media-play")));
		// The whole waveform, not a part of it: the row around it is as high as the waveform it holds.
		CHECK(extent(box("#media-wave"), "height") == extent(box(".media-wave-row"), "height"));
	};

	// Loops & Samples, the page with the columns' titles, and the File Browser have them.
	allInSight("library");
	// A row and Play are reachable there: the mouse selects the file and starts its preview (pp. 783-785).
	f.click(f.row("Bass.wav"));
	f.click("#media-play");
	REQUIRE(f.app.waitUntil([&f] { return !f.previews().empty(); }));
	CHECK(f.previews().back().at("file") == f.path("Bass.wav"));
	REQUIRE(f.wait("#media-play.checked"));
	f.click("#media-play");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-play.checked").empty(); }));

	f.page("browser");
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#media-rack.page-browser").empty(); }));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Names all = f.rows();
			return std::find(all.begin(), all.end(), "My Loops") != all.end();
		}));
	f.click(f.row("My Loops"), 2);
	REQUIRE(f.shows({"deep", "Bass.wav", "Drums.wav", "Groove.mid"}));
	allInSight("browser");
}

TEST_CASE("the media rack's waveform ends a selection drag released outside it", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	f.click(f.row("Drums.wav"));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "96000";
		}));
	const Json box = f.elements("#media-wave").at(0).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>();
	const int w = box.at("width").get<int>();
	const int h = box.at("height").get<int>();
	f.app.ui().drag(std::nullopt, {"", 0, ui::Point{x + (w / 2), y + (h / 2)}}, {"", 0, ui::Point{x - 3, y + (h / 2)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json shown = f.elements("#media-selection.shown").at(0).at("box");
	f.app.ui().move(std::nullopt, {"", 0, ui::Point{x + (w / 4), y + (h / 2)}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.elements("#media-selection.shown").empty());
	const Json after = f.elements("#media-selection.shown").at(0).at("box");
	CHECK(after.at("x").get<double>() == shown.at("x").get<double>());
	CHECK(after.at("width").get<double>() == shown.at("width").get<double>());
}

TEST_CASE("the media rack drops a waveform request for a file that is no longer selected", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	test::HeldJob held(f.app.engine(), "audioFile.peaks");
	f.click(f.row("Drums.wav"));
	REQUIRE(held.waitUntilHeld());
	const uint64_t first = held.job();
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().binding().waiting() == 0; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(f.row("Bass.wav"));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json wave = f.elements("#media-wave");
			return !wave.empty() &&
				wave[0].value("attributes", Json::object()).value("peakframes", std::string()) == "48000";
		}));
	REQUIRE(held.release());
	CHECK(f.app.waitUntil(
		[&f, first] { return f.app.call("job.get", {{"job", first}}).at("job").at("state") == "cancelled"; }));
}

TEST_CASE("the media rack's Loops & Samples page lists only audio, MIDI and MIDI loops", "[ui]")
{
	Fixture f;
	std::ofstream(f.loops / "Quiet.trackpreset") << "preset";
	std::ofstream(f.loops / "Verb.vstpreset") << "preset";
	std::ofstream(f.loops / "Beat.patternbank") << "pattern";
	std::ofstream(f.loops / "Clip.mov") << "video";
	std::ofstream(f.loops / "Song.dawproject") << "project";
	fs::copy_file(f.loops / "Groove.mid", f.loops / "Groove.midiloop");
	f.addFavorite();
	f.page("library");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Groove.midiloop", "Snare.wav"}));

	// A MIDI loop goes into the project as a MIDI file.
	f.click(f.row("Groove.midiloop"), 2);
	REQUIRE(f.app.waitUntil([&f] { return f.project().at("midiParts").size() == 1; }));

	// Other types show in the folder pages but can't be inserted or dragged yet.
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Names all = f.rows();
			return std::find(all.begin(), all.end(), "Verb.vstpreset") != all.end() &&
				std::find(all.begin(), all.end(), "Clip.mov") != all.end();
		}));
	f.click(f.row("Clip.mov"), 2);
	CHECK(f.message() == "This file type can't be inserted into the project yet.");
	f.addTrack("audio");
	const size_t before = f.project().at("midiParts").size();
	f.drag("Verb.vstpreset", f.lanes(80, 10));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.project().at("midiParts").size() == before);
	CHECK(f.project().at("audioEvents").empty());
	f.click(f.row("Verb.vstpreset"), 1, ui::MouseButton::Right);
	CHECK_FALSE(f.elements("#media-insert:disabled").empty());
}

TEST_CASE("the media rack previews a loop of slices without the previewer's tempo options", "[ui]")
{
	Fixture f;
	const fs::path rex =
		(fs::path(GNUBASE_TEST_DATA_DIR) / "../../ext/velociloops/tests/data/120Stereo.rx2").lexically_normal();
	fs::copy_file(rex, f.loops / "Loop.rx2");
	f.addFavorite();
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Names all = f.rows();
			return std::find(all.begin(), all.end(), "Loop.rx2") != all.end();
		}));
	f.click(f.row("Loop.rx2"));
	f.click("#media-half");
	f.click("#media-transpose", 2);
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().text(std::nullopt, "5");
	f.app.ui().key(std::nullopt, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click("#media-link-tempo");
	const size_t before = f.previews().size();
	f.click("#media-play");
	REQUIRE(f.app.waitUntil([&f, before] { return f.previews().size() > before; }));
	const Json preview = f.previews().back();
	CHECK(preview.at("file") == f.path("Loop.rx2"));
	CHECK(!preview.contains("speed")); // the loop plays at its own tempo (p. 785)
	CHECK(!preview.contains("keepPitch"));
	CHECK(!preview.contains("transpose"));
	CHECK(!preview.contains("linkTempo"));
	CHECK(preview.at("position") == 0);
}

TEST_CASE("the media rack's Presets and User Presets pages list the preset files and the user's own presets", "[ui]")
{
	Fixture f;
	// Preset files of the scanned folder, one of each media type (p. 781).
	std::ofstream(f.loops / "Quiet.trackpreset") << "preset";
	std::ofstream(f.loops / "Verb.vstpreset") << "preset";
	std::ofstream(f.loops / "Glue.strippreset") << "preset";
	std::ofstream(f.loops / "Master.fxchainpreset") << "preset";
	std::ofstream(f.loops / "Beat.patternbank") << "pattern";
	std::ofstream(f.loops / "Clip.mov") << "video";
	f.addFavorite();
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite");
	REQUIRE(f.shows({"Bass.wav", "Beat.patternbank", "Clip.mov", "Drums.wav", "Glue.strippreset", "Groove.mid",
		"Master.fxchainpreset", "Quiet.trackpreset", "Snare.wav", "Verb.vstpreset"}));

	// The Home page's tiles include Presets and User Presets (p. 762).
	f.click("#media-home");
	REQUIRE(f.wait("#media-tile-presets"));
	CHECK_FALSE(f.elements("#media-tile-userPresets").empty());
	f.click("#media-tile-presets");
	REQUIRE(f.wait("#media-tile-pluginPresets"));
	for (const char* tile : {"trackPresets", "pluginPresets", "stripPresets", "fxChainPresets", "patterns"})
		CHECK_FALSE(f.elements(std::string("#media-tile-") + tile).empty());

	// A preset page shows the files of its media type, and the Media Types selector says which.
	f.page("pluginPresets");
	CHECK(f.shows({"Verb.vstpreset"}));
	f.click(f.row("Verb.vstpreset"), 2);
	CHECK(f.message() == "This file type can't be inserted into the project yet.");
	f.page("patterns");
	CHECK(f.shows({"Beat.patternbank"}));
	f.page("stripPresets");
	CHECK(f.shows({"Glue.strippreset"}));
	f.page("fxChainPresets");
	CHECK(f.shows({"Master.fxchainpreset"}));
	// The selector lists all the media types (p. 781).
	f.click("#media-home");
	f.page("library");
	const Json options = f.elements("#media-type").at(0).at("options");
	Names texts;
	for (const Json& option : options)
		texts.push_back(option.at("text").get<std::string>());
	CHECK(texts ==
		Names{"All Media Types", "Audio Files", "MIDI Files", "MIDI Loops", "Patterns", "Track Presets",
			"Plug-in Presets", "Strip Presets", "FX Chain Presets", "Video Files", "Projects"});
	f.click("#media-type");
	for (int i = 0; i < 9; ++i)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#media-type");
	CHECK(f.shows({"Clip.mov"})); // the tenth option: Video Files

	// The User Presets page shows the user's own track presets and FX chain presets.
	const uint64_t track = f.addTrack("audio");
	f.app.call("track.savePreset", {{"tracks", {track}}, {"name", "Quiet"}});
	f.app.call(
		"channel.saveFxChainPreset", {{"channel", f.project().at("tracks").at(0).at("channel")}, {"name", "Master"}});
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("channel.fxChainPresets").at("presets").size() == 1; }));
	f.page("userPresets");
	CHECK(f.shows({"Quiet", "Master"}));
	// Double-clicking an FX chain preset loads it onto the selected track (p. 803).
	f.click("#track-list listitem[value=\"" + std::to_string(track) + "\"]"); // select the track
	f.click(f.row("Master"), 2);
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json log = f.app.call("engine.commandLog");
			return std::any_of(log.at("commands").begin(), log.at("commands").end(),
				[](const Json& entry) { return entry.at("command") == "channel.loadFxChainPreset"; });
		}));
}

TEST_CASE("instruments, effects and presets drop onto the inspector", "[ui]")
{
	Fixture f;
	f.app.appUi().docking().open("inspector");
	f.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t audio = f.addTrack("audio");
	const uint64_t synth = f.addTrack("instrument");

	// An instrument dropped on an instrument track's inspector exchanges its instrument (p. 769).
	f.selectTrack(synth);
	REQUIRE(f.inspectorShows(synth));
	f.page("instruments");
	REQUIRE(f.app.waitUntil([&] { return !f.rows().empty(); }));
	const std::string instrumentName = f.rows().front();
	const std::string instrument = f.pluginId("instrument", instrumentName);
	REQUIRE(!instrument.empty());
	f.dropAt(instrumentName, {"", 0, f.pointIn(".inspector .inspector-header")});
	REQUIRE(f.app.waitUntil([&] { return f.channelValues(synth).at("instrument") == instrument; }));
	CHECK(f.project().at("tracks").size() == 2);
	// On an audio track's inspector an instrument changes nothing.
	f.selectTrack(audio);
	REQUIRE(f.inspectorShows(audio));
	f.dropAt(instrumentName, {"", 0, f.pointIn(".inspector .inspector-header")});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.project().at("tracks").size() == 2);

	// The Inserts and Sends sections take effects as inserts (p. 770).
	for (const char* above : {"basics", "routing"})
	{
		const std::string section = std::string(".inspector [section=") + above + "]";
		if (f.elements(section + ".collapsed").empty())
			f.click(section + " .section-header");
	}
	f.page("effects");
	REQUIRE(f.app.waitUntil([&] { return !f.rows().empty(); }));
	f.click("#media-search");
	f.app.ui().text(std::nullopt, "delay");
	REQUIRE(f.app.waitUntil([&] { return f.rows().size() == 1; }));
	const std::string effectName = f.rows().front();
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());
	f.dropAt(effectName, {"", 0, f.pointIn(".inspector [section=inserts]")});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.insertsOf(audio)[0].at("plugin").get<std::string>() == effect);
	f.dropAt(effectName, {"", 0, f.pointIn(".inspector [section=sends]")});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 2; }));

	// An FX chain preset dropped on the Inserts section replaces the inserts (p. 803).
	const uint64_t channel = f.channelOf(audio);
	f.app.call("channel.saveFxChainPreset", {{"channel", channel}, {"name", "Stage"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("channel.fxChainPresets").at("presets").size() == 1; }));
	for (const Json& slot : f.insertsOf(audio))
		f.app.call("plugin.remove", {{"slot", slot.at("id")}});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).empty(); }));

	// A track preset dropped on the inspector gives the shown track its settings (p. 770).
	f.app.call("channel.set", {{"channel", channel}, {"volume", -12.0}});
	f.app.call("track.savePreset", {{"tracks", {audio}}, {"name", "Quiet"}});
	f.app.call("channel.set", {{"channel", channel}, {"volume", 0.0}});
	REQUIRE(f.app.waitUntil([&] { return f.channelValues(audio).at("volume") == 0.0; }));
	f.click("#media-search");
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().key(std::nullopt, "Backspace");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.page("userPresets");
	REQUIRE(f.shows({"Quiet", "Stage"}));
	f.dropAt("Stage", {"", 0, f.pointIn(".inspector [section=inserts]")});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 2; }));
	CHECK(f.app.call("history.get").at("steps").back().value("action", std::string()) == "Load FX chain preset");
	f.dropAt("Quiet", {"", 0, f.pointIn(".inspector .inspector-header")});
	REQUIRE(f.app.waitUntil([&] { return f.channelValues(audio).at("volume") == -12.0; }));
}

TEST_CASE("effects and FX chain presets drop onto the mixer's inserts and sends sections", "[ui]")
{
	const bool wayland = GENERATE(false, true);
	const bool floating = GENERATE(false, true);
	CAPTURE(wayland, floating);
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	const uint64_t channel = f.channelOf(audio);
	f.app.keys().run("window.mixer", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = f.app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip, mixer).empty(); }));
	for (const char* section : {"pre", "eq", "strip", "inserts"})
		f.app.appUi().docking().setSectionHidden("mixer1", "channel", section, true);
	f.app.appUi().docking().setSectionHidden("mixer1", "channel", "sends", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=sends]", mixer).empty(); }));

	std::optional<ui::WindowId> rackWindow;
	if (floating)
	{
		f.app.ui().key(f.app.main().id(), "F5");
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const ui::Window* found = f.app.appUi().docking().windowOf("media");
				return found != nullptr && found->id() != f.app.main().id();
			}));
		rackWindow = f.app.appUi().docking().windowOf("media")->id();
	}
	const std::string effectName = f.findEffect(rackWindow);
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());

	// The mixer window in front of the rack's window takes the drop.
	f.app.shell().raise(mixer);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropIn(effectName, rackWindow, mixer, f.pointIn(strip + " [section=sends]", mixer), wayland);
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.insertsOf(audio)[0].at("plugin").get<std::string>() == effect);

	// An FX chain preset dropped on the Inserts section replaces the channel's inserts (p. 803).
	f.stageFxChain(channel, rackWindow);
	f.app.appUi().docking().setSectionHidden("mixer1", "channel", "inserts", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=inserts]", mixer).empty(); }));
	f.app.shell().raise(mixer);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropIn("Stage", rackWindow, mixer, f.pointIn(strip + " [section=inserts]", mixer), wayland);
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.app.call("history.get").at("steps").back().value("action", std::string()) == "Load FX chain preset");
}

TEST_CASE("effects and FX chain presets drop onto the channel settings window's inserts and sends sections", "[ui]")
{
	const bool wayland = GENERATE(false, true);
	CAPTURE(wayland);
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	const uint64_t channel = f.channelOf(audio);
	REQUIRE(f.app.appUi().openChannelSettings(audio) != nullptr);
	const ui::WindowId settings = f.app.appUi().channelSettingsWindow();
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip, settings).empty(); }));
	for (const char* section : {"pre", "eq", "strip", "inserts"})
		f.app.appUi().docking().setSectionHidden("channelSettings", "channel", section, true);
	f.app.appUi().docking().setSectionHidden("channelSettings", "channel", "sends", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=sends]", settings).empty(); }));

	const std::string effectName = f.findEffect();
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());
	f.app.shell().raise(settings);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropIn(effectName, std::nullopt, settings, f.pointIn(strip + " [section=sends]", settings), wayland);
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.insertsOf(audio)[0].at("plugin").get<std::string>() == effect);

	f.stageFxChain(channel);
	f.app.appUi().docking().setSectionHidden("channelSettings", "channel", "inserts", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=inserts]", settings).empty(); }));
	f.app.shell().raise(settings);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropIn("Stage", std::nullopt, settings, f.pointIn(strip + " [section=inserts]", settings), wayland);
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.app.call("history.get").at("steps").back().value("action", std::string()) == "Load FX chain preset");
}

TEST_CASE("effects and FX chain presets drop onto the lower zone mixer's inserts and sends sections", "[ui]")
{
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	const uint64_t channel = f.channelOf(audio);
	f.app.ui().key(f.app.main().id(), "Alt+F3");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().lowerZoneMixer() != nullptr; }));
	const std::string strip = "#lower-zone .mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip).empty(); }));
	f.app.appUi().docking().setSize("project", "lower", 320);
	for (const char* section : {"pre", "eq", "strip", "inserts"})
		f.app.appUi().docking().setSectionHidden("project", "channel", section, true);
	f.app.appUi().docking().setSectionHidden("project", "channel", "sends", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=sends]").empty(); }));

	const std::string effectName = f.findEffect();
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());
	f.dropAt(effectName, {"", 0, f.pointIn(strip + " [section=sends]")});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.insertsOf(audio)[0].at("plugin").get<std::string>() == effect);

	f.stageFxChain(channel);
	f.app.appUi().docking().setSectionHidden("project", "channel", "inserts", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=inserts]").empty(); }));
	f.dropAt("Stage", {"", 0, f.pointIn(strip + " [section=inserts]")});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.app.call("history.get").at("steps").back().value("action", std::string()) == "Load FX chain preset");
}

TEST_CASE("an effect dropped on a mixer window overlapping the track list becomes an insert and adds no track", "[ui]")
{
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	const uint64_t channel = f.channelOf(audio);
	f.app.keys().run("window.mixer", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = f.app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip, mixer).empty(); }));
	for (const char* section : {"pre", "eq", "strip", "inserts"})
		f.app.appUi().docking().setSectionHidden("mixer1", "channel", section, true);
	f.app.appUi().docking().setSectionHidden("mixer1", "channel", "sends", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=sends]", mixer).empty(); }));
	const std::string effectName = f.findEffect();
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());

	// Put the mixer window over the project window so that its Sends section lies where the track list is.
	const ui::WindowId project = f.app.main().id();
	const Json list = f.elements("#track-list").at(0).at("box");
	const ui::Point inProject{list.at("x").get<int>() + 20, list.at("y").get<int>() + 20};
	const ui::Point inMixer = f.pointIn(strip + " [section=sends]", mixer);
	const ui::Rect projectBounds = f.app.shell().bounds(project);
	const ui::Size projectPixels = f.app.main().pixelSize();
	const double screenX =
		projectBounds.x + (static_cast<double>(inProject.x) * projectBounds.width / projectPixels.width);
	const double screenY =
		projectBounds.y + (static_cast<double>(inProject.y) * projectBounds.height / projectPixels.height);
	const ui::Rect mixerBounds = f.app.shell().bounds(mixer);
	const ui::Size mixerPixels = f.app.shell().find(mixer)->pixelSize();
	ui::Rect placed = mixerBounds;
	placed.x = static_cast<int>(
		std::lround(screenX - (inMixer.x * static_cast<double>(mixerBounds.width) / mixerPixels.width)));
	placed.y = static_cast<int>(
		std::lround(screenY - (inMixer.y * static_cast<double>(mixerBounds.height) / mixerPixels.height)));
	f.app.shell().setBounds(mixer, placed);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().raise(mixer);
	f.app.shell().step(std::chrono::milliseconds(0));

	// With the mixer in front, the drop over the track list becomes an insert and adds no track.
	const size_t tracks = f.project().at("tracks").size();
	f.dropAt(effectName, {"", 0, inProject});
	REQUIRE(f.app.waitUntil([&] { return f.insertsOf(audio).size() == 1; }));
	CHECK(f.insertsOf(audio)[0].at("plugin").get<std::string>() == effect);
	CHECK(f.project().at("tracks").size() == tracks);

	// With the project window in front, the same point is the track list: the effect adds an effect track.
	f.app.shell().raise(project);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropAt(effectName, {"", 0, inProject});
	REQUIRE(f.app.waitUntil([&] { return f.project().at("tracks").size() == tracks + 1; }));
	CHECK(f.insertsOf(audio).size() == 1);
}

TEST_CASE("an effect dropped over the track list under a minimized mixer window adds an effect track", "[ui]")
{
	Fixture f;
	const uint64_t audio = f.addTrack("audio");
	const uint64_t channel = f.channelOf(audio);
	f.app.keys().run("window.mixer", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = f.app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip, mixer).empty(); }));
	for (const char* section : {"pre", "eq", "strip", "inserts"})
		f.app.appUi().docking().setSectionHidden("mixer1", "channel", section, true);
	f.app.appUi().docking().setSectionHidden("mixer1", "channel", "sends", false);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(strip + " [section=sends]", mixer).empty(); }));
	const std::string effectName = f.findEffect();
	const std::string effect = f.pluginId("effect", effectName);
	REQUIRE(!effect.empty());

	// Put the mixer window over the project window so that its Sends section lies where the track list is.
	const ui::WindowId project = f.app.main().id();
	const Json list = f.elements("#track-list").at(0).at("box");
	const ui::Point inProject{list.at("x").get<int>() + 20, list.at("y").get<int>() + 20};
	const ui::Point inMixer = f.pointIn(strip + " [section=sends]", mixer);
	const ui::Rect projectBounds = f.app.shell().bounds(project);
	const ui::Size projectPixels = f.app.main().pixelSize();
	const double screenX =
		projectBounds.x + (static_cast<double>(inProject.x) * projectBounds.width / projectPixels.width);
	const double screenY =
		projectBounds.y + (static_cast<double>(inProject.y) * projectBounds.height / projectPixels.height);
	const ui::Rect mixerBounds = f.app.shell().bounds(mixer);
	const ui::Size mixerPixels = f.app.shell().find(mixer)->pixelSize();
	ui::Rect placed = mixerBounds;
	placed.x = static_cast<int>(
		std::lround(screenX - (inMixer.x * static_cast<double>(mixerBounds.width) / mixerPixels.width)));
	placed.y = static_cast<int>(
		std::lround(screenY - (inMixer.y * static_cast<double>(mixerBounds.height) / mixerPixels.height)));
	f.app.shell().setBounds(mixer, placed);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().raise(mixer);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().minimize(mixer);
	f.app.shell().step(std::chrono::milliseconds(0));
	if (!f.app.shell().covered(mixer, {static_cast<int>(screenX), static_cast<int>(screenY), 1, 1}))
		SKIP("this window system cannot minimize windows");

	const size_t tracks = f.project().at("tracks").size();
	f.dropAt(effectName, {"", 0, inProject});
	REQUIRE(f.app.waitUntil([&] { return f.project().at("tracks").size() == tracks + 1; }));
	CHECK(f.insertsOf(audio).empty());
}

TEST_CASE("the media rack filters its results with logical filter lines", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Drums.wav")}}, {"attributes", {{"category", "Drums"}, {"rating", 5}}}});
	f.app.call("mediaLibrary.setAttributes",
		{{"files", {f.path("Bass.wav")}}, {"attributes", {{"category", "Bass"}, {"rating", 3}}}});
	f.openFavorite();
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// A line's drop-down list, by the place of its option: the first click opens the list, the last one commits.
	const auto choose = [&f](const std::string& id, int place)
	{
		f.click(id);
		for (int i = 0; i < place; ++i)
			f.app.ui().key(std::nullopt, "Down");
		f.click(id);
	};

	// Logical puts filter lines in place of the attribute lists (reference manual pp. 791-793).
	REQUIRE(f.wait("#media-logical-toggle"));
	f.click("#media-logical-toggle");
	REQUIRE(f.wait("#media-logical-value-0"));
	CHECK(f.elements("#media-filter-category").empty());

	// A line of Any Attribute that contains a word: the name or one of the attributes.
	f.click("#media-logical-value-0");
	f.app.ui().text(std::nullopt, "drum");
	CHECK(f.shows({"Drums.wav"}));
	f.click("#media-logical-value-0");
	f.app.ui().key(std::nullopt, "Ctrl+A");
	f.app.ui().text(std::nullopt, "bass");
	CHECK(f.shows({"Bass.wav"}));

	// Another line, of the rating at least 4, which every file must fit too: Bass.wav's rating is 3.
	f.click("#media-logical-add-0");
	REQUIRE(f.wait("#media-logical-value-1"));
	choose("#media-logical-attribute-1", 13); // Any Attribute, Name, Media Type, ..., Rating
	choose("#media-logical-operator-1", 4);   // contains, matchesWords, omits, equals, atLeast
	f.click("#media-logical-value-1");
	f.app.ui().text(std::nullopt, "4");
	CHECK(f.shows({}));

	// Without the Bass line, the rating leaves Drums.wav.
	f.click("#media-logical-remove-0");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#media-logical-attribute-0").size() == 1; }));
	CHECK(f.shows({"Drums.wav"}));

	// in range compares two numbers, and the line shows its upper limit only then.
	f.click("#media-logical-add-0");
	REQUIRE(f.wait("#media-logical-attribute-1"));
	CHECK(f.elements("#media-logical-to-1").empty());
	choose("#media-logical-attribute-1", 13);
	choose("#media-logical-operator-1", 6); // inRange
	REQUIRE(f.wait("#media-logical-to-1"));
	f.click("#media-logical-value-1");
	f.app.ui().text(std::nullopt, "4");
	f.click("#media-logical-to-1");
	f.app.ui().text(std::nullopt, "5");
	CHECK(f.shows({"Drums.wav"}));

	// Reset Filter goes back to the attribute lists and to every file.
	f.click("#media-filter-reset");
	REQUIRE(f.wait("#media-filter-category"));
	CHECK(f.elements("#media-logical-value-0").empty());
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
}

TEST_CASE("the media rack filters by the attributes the user defined", "[ui]")
{
	Fixture f;
	f.addFavorite();
	f.openFavorite();
	REQUIRE(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// An attribute of the user's own joins those a filter line shows (reference manual p. 800).
	REQUIRE(f.app.call("mediaLibrary.addUserAttribute", {{"name", "Mood"}, {"type", "text"}}).contains("attribute"));
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Groove.mid")}}, {"user", {{"Mood", "calm"}}}});
	f.click("#media-logical-toggle");
	REQUIRE(f.wait("#media-logical-attribute-0"));
	const auto options = [&f]
	{
		const Json shown = f.elements("#media-logical-attribute-0");
		return shown.empty() ? Json::array() : shown.at(0).at("options");
	};
	REQUIRE(f.app.waitUntil(
		[&options]
		{
			const Json all = options();
			return std::any_of(all.begin(), all.end(), [](const Json& option) { return option.at("value") == "Mood"; });
		}));
	const Json all = options();
	const auto place =
		std::find_if(all.begin(), all.end(), [](const Json& option) { return option.at("value") == "Mood"; });
	f.click("#media-logical-attribute-0");
	for (auto at = all.begin(); at != place; ++at)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#media-logical-attribute-0");
	f.click("#media-logical-value-0");
	f.app.ui().text(std::nullopt, "calm");
	CHECK(f.shows({"Groove.mid"}));

	// Taking the attribute away takes it out of the list, and the line goes back to Any Attribute with the value
	// the user typed, which no file has then: no file fits.
	REQUIRE(f.app.call("mediaLibrary.removeUserAttribute", {{"name", "Mood"}}).is_object());
	CHECK(f.app.waitUntil(
		[&options]
		{
			const Json others = options();
			return std::none_of(
				others.begin(), others.end(), [](const Json& option) { return option.at("value") == "Mood"; });
		}));
	CHECK(f.shows({}));

	// Reset Filter goes back to every file.
	f.click("#media-filter-reset");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));

	// A yes-and-no attribute's value is a list of Yes and No (p. 800), which sends true or false.
	f.app.call("mediaLibrary.addUserAttribute", {{"name", "Loop"}, {"type", "boolean"}});
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"user", {{"Loop", true}}}});
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Drums.wav")}}, {"user", {{"Loop", false}}}});
	f.click("#media-logical-toggle");
	REQUIRE(f.wait("#media-logical-attribute-0"));
	REQUIRE(f.app.waitUntil(
		[&options]
		{
			const Json listed = options();
			return std::any_of(
				listed.begin(), listed.end(), [](const Json& option) { return option.at("value") == "Loop"; });
		}));
	const Json listed = options();
	const auto loop =
		std::find_if(listed.begin(), listed.end(), [](const Json& option) { return option.at("value") == "Loop"; });
	f.click("#media-logical-attribute-0");
	for (auto at = listed.begin(); at != loop; ++at)
		f.app.ui().key(std::nullopt, "Down");
	f.click("#media-logical-attribute-0");
	// The field gives way to the list, which has no choice yet, so the line doesn't count.
	REQUIRE(f.wait("#media-logical-bool-0"));
	CHECK(f.elements("#media-logical-value-0").empty());
	const Json yesNo = f.elements("#media-logical-bool-0").at(0).at("options");
	REQUIRE(yesNo.size() == 3);
	CHECK(yesNo[1].at("text") == "Yes");
	CHECK(yesNo[2].at("text") == "No");
	CHECK(f.shows({"Bass.wav", "Drums.wav", "Groove.mid", "Snare.wav"}));
	f.click("#media-logical-bool-0");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#media-logical-bool-0");
	CHECK(f.shows({"Bass.wav"}));
	// No finds the files of the other value.
	f.click("#media-logical-bool-0");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#media-logical-bool-0");
	CHECK(f.shows({"Drums.wav"}));

	// A text attribute in the same line takes the value the list left, and the field shows it: the line never hides
	// the value it filters with, so the file it finds is one whose comment has it.
	f.app.call("mediaLibrary.setAttributes", {{"files", {f.path("Bass.wav")}}, {"attributes", {{"comment", "false"}}}});
	const Json texts = options();
	const auto placeOf = [&texts](const char* name)
	{
		return std::find_if(
			texts.begin(), texts.end(), [name](const Json& option) { return option.at("value") == name; });
	};
	const auto comment = placeOf("comment");
	const auto loopPlace = placeOf("Loop");
	REQUIRE(comment != texts.end());
	REQUIRE(loopPlace != texts.end());
	// The list opens at the line's Loop, so Up counts back to Comment, which comes before it.
	const int steps = static_cast<int>(std::distance(comment, loopPlace));
	f.click("#media-logical-attribute-0");
	for (int i = 0; i < steps; ++i)
		f.app.ui().key(std::nullopt, "Up");
	f.click("#media-logical-attribute-0");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json field = f.elements("#media-logical-value-0");
			return !field.empty() && field.at(0).at("value") == "false";
		}));
	CHECK(f.elements("#media-logical-bool-0").empty());
	CHECK(f.elements("#media-logical-attribute-0").at(0).at("value") == "comment");
	CHECK(f.shows({"Bass.wav"}));
}

TEST_CASE("strip and equalizer presets drop onto the inspector's Strip and Equalizer sections", "[ui]")
{
	Fixture f;
	f.app.appUi().docking().open("inspector");
	f.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t audio = f.addTrack("audio");
	std::ofstream(f.loops / "Glue.strippreset")
		<< R"({"version": 1, "strip": {"compressor": {"on": true, "ratio": 7}}})";
	std::ofstream(f.loops / "Air.eqpreset")
		<< R"({"version": 1, "eq": {"bands": [{"band": 4, "on": true, "gain": 5}]}})";
	f.addFavorite();
	f.selectTrack(audio);
	REQUIRE(f.inspectorShows(audio));
	const auto channel = [&f, audio] { return f.channelValues(audio); };
	f.page("favorites");
	REQUIRE(f.wait("button.media-tile.favorite"));
	f.click("button.media-tile.favorite");
	REQUIRE(f.shows({"Air.eqpreset", "Bass.wav", "Drums.wav", "Glue.strippreset", "Groove.mid", "Snare.wav"}));
	f.page("stripPresets");
	REQUIRE(f.shows({"Glue.strippreset"}));
	// On another section it changes nothing.
	const Json before = channel().at("strip");
	f.dropAt("Glue.strippreset", {"", 0, f.pointIn(".inspector .inspector-header")});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(channel().at("strip") == before);
	// Without the sections above them, both are in the window.
	for (const char* section : {"basics", "routing", "sends", "quickControls", "trackVersions"})
		f.app.appUi().docking().setSectionHidden("project", "inspector", section, true);
	for (const char* section : {"eq", "strip"})
		f.app.appUi().docking().setSectionHidden("project", "inspector", section, false);
	const std::string sections = ".inspector [sections=inspector] > ";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return !f.elements(sections + "[section=strip]").empty() &&
				f.elements(sections + "[section=basics]").empty();
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.dropAt("Glue.strippreset", {"", 0, f.pointIn(".inspector [sections=inspector] > [section=strip]")});
	REQUIRE(f.app.waitUntil([&] { return channel().at("strip").at("compressor").at("ratio") == 7.0; }));
	f.page("pluginPresets"); // the equalizer's are among those (p. 781)
	REQUIRE(f.shows({"Air.eqpreset"}));
	f.dropAt("Air.eqpreset", {"", 0, f.pointIn(".inspector [sections=inspector] > [section=eq]")});
	CHECK(f.app.waitUntil([&] { return channel().at("eq").at("bands").at(3).at("gain") == 5.0; }));
}
