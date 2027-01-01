// SPDX-License-Identifier: GPL-3.0-or-later
// Track visibility in the UI (#166, docs/features/track-visibility.md): the Visibility tab's Track page, Sync
// Visibility of Project and Mixer and the Track Visibility Configurations, driven with ui::Automation as MCP's UI tools
// drive them.
#include "uiapp.h"

#include "engine/engine.h"
#include "ui/automation.h"
#include "ui/docking.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	using Window = std::optional<ui::WindowId>;

	Json elements(test::UiApp& app, Window window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	bool has(test::UiApp& app, Window window, const std::string& selector, const std::string& name)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && has(found.at(0), name);
	}

	void click(
		test::UiApp& app, Window window, const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}

	struct Added
	{
		uint64_t track = 0;
		uint64_t channel = 0;
	};

	Added addTrack(test::UiApp& app, const std::string& type, const std::string& name)
	{
		const Json added = app.call("track.add", {{"type", type}, {"name", name}});
		return {added.at("track").at("id").get<uint64_t>(), added.at("channel").at("id").get<uint64_t>()};
	}

	std::string item(uint64_t track)
	{
		return ".track-visibility-item[track=\"" + std::to_string(track) + "\"]";
	}

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	}

	Json hidden(test::UiApp& app)
	{
		return app.call("trackVisibility.get").at("hidden");
	}

	// The channels a mixer's strips show, in order.
	std::vector<uint64_t> strips(test::UiApp& app, Window window, const std::string& within = "")
	{
		std::vector<uint64_t> ids;
		for (const Json& strip : elements(app, window, within + " .mixer-channel"))
			ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
		return ids;
	}

	bool shows(const std::vector<uint64_t>& ids, uint64_t id)
	{
		return std::find(ids.begin(), ids.end(), id) != ids.end();
	}
}

TEST_CASE("the Visibility tab's Track page hides tracks in the track list and the lower zone's mixer", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const Added keys = addTrack(app, "instrument", "Keys");
	app.appUi().docking().open("visibility");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 3; }));
	CHECK(has(app, std::nullopt, item(bass.track), "checked"));
	CHECK(elements(app, std::nullopt, item(bass.track)).at(0).value("text", "") == "Bass");

	// A click hides a track (reference manual p. 81): the track list and the event display leave it out.
	click(app, std::nullopt, item(bass.track));
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{bass.track}; }));
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(bass.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, item(bass.track), "checked"));
	CHECK(!has(app, std::nullopt, row(guitar.track), "filtered"));

	// The lower zone's mixer follows (p. 82), and a channel hidden there hides its track.
	app.ui().key(std::nullopt, "Alt+F3");
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().showing("mixer"); }));
	REQUIRE(app.waitUntil([&] { return shows(strips(app, std::nullopt, "#lower-zone"), guitar.channel); }));
	CHECK(!shows(strips(app, std::nullopt, "#lower-zone"), bass.channel));
	app.call("mixer.set", {{"mixer", "lower"}, {"hidden", {keys.channel}}});
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{keys.track}; }));
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, item(keys.track), "checked"); }));
	CHECK(has(app, std::nullopt, item(bass.track), "checked"));

	// Shift-click shows only that track.
	click(app, std::nullopt, item(keys.track), {"shift"});
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track, bass.track}; }));
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(keys.track), "filtered"); }));
	CHECK(has(app, std::nullopt, row(guitar.track), "filtered"));

	// The tabs at the bottom switch to the lower zone editor's visibility and back (p. 80).
	CHECK(has(app, std::nullopt, ".visibility-page[page=editor]", "hidden"));
	click(app, std::nullopt, ".visibility-tab[page=editor]");
	CHECK(!has(app, std::nullopt, ".visibility-page[page=editor]", "hidden"));
	CHECK(has(app, std::nullopt, ".visibility-page[page=track]", "hidden"));
	CHECK(has(app, std::nullopt, ".visibility-tab[page=editor]", "checked"));
	click(app, std::nullopt, ".visibility-tab[page=track]");
	CHECK(!has(app, std::nullopt, ".visibility-page[page=track]", "hidden"));
}

TEST_CASE("Sync Visibility of Project and Mixer links the track visibility with a mixer window's", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	app.call("trackVisibility.set", {{"hidden", {bass.track}}});
	app.ui().key(std::nullopt, "F3");
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window mixer = app.appUi().mixerWindow(1);
	REQUIRE(app.waitUntil([&] { return shows(strips(app, mixer), bass.channel); })); // not synced yet

	// The Track page's = menu syncs the first mixer window (reference manual p. 82): it takes the tracks' visibility.
	app.appUi().docking().open("visibility");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 2; }));
	click(app, std::nullopt, "#track-visibility-sync");
	click(app, std::nullopt, "#track-visibility-sync-menu menuitem[sync=window1]");
	REQUIRE(app.waitUntil([&] { return app.call("trackVisibility.get").at("sync") == "window1"; }));
	REQUIRE(app.waitUntil([&] { return !shows(strips(app, mixer), bass.channel); }));
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, "#track-visibility-sync", "checked"); }));

	// The mixer window's Visibility tab shows the link (p. 442) and hides tracks with their channels.
	app.appUi().docking().setVisible("mixer1", "left", true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(app, mixer, "#mixer-visibility-sync", "checked"); }));
	click(app, mixer, ".mixer-visibility-item[visibility=" + std::to_string(guitar.channel) + "]");
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track, bass.track}; }));
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));

	// Its button switches the link off; the window then keeps its own visibility.
	click(app, mixer, "#mixer-visibility-sync");
	REQUIRE(app.waitUntil([&] { return app.call("trackVisibility.get").at("sync").get<std::string>().empty(); }));
	REQUIRE(app.waitUntil([&] { return !has(app, mixer, "#mixer-visibility-sync", "checked"); }));
	app.call("trackVisibility.set", {{"hidden", Json::array()}});
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(!shows(strips(app, mixer), guitar.channel));
}

TEST_CASE("Track Visibility Configurations add, apply, update, rename and delete configurations", "[ui]")
{
	test::UiApp app({1200, 700});
	// The toolbar has room for the configurations at this dp ratio, also where CI's Linux display makes the window 1024
	// pixels wide.
	app.setDpRatio(0.8F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const auto configurations = [&app] { return app.call("trackVisibility.get").at("configurations"); };
	const auto text = [&app]
	{ return elements(app, std::nullopt, "#track-visibility-configurations").at(0).value("text", ""); };
	const auto choose = [&app](const std::string& selector)
	{
		click(app, std::nullopt, "#track-visibility-configurations");
		click(app, std::nullopt, "#track-visibility-configurations-menu " + selector);
	};
	app.call("trackVisibility.set", {{"hidden", {bass.track}}});

	// Add Configuration: the tracks hidden now, under the name typed (reference manual p. 455).
	choose("menuitem[visibility-configuration=add]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#visibility-configuration-name").size() == 1; }));
	const auto control = [&app](const std::string& id, const char* name)
	{
		const Json found = elements(app, std::nullopt, id);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).value(name, std::string());
	};
	CHECK(control("#visibility-configuration-name", "title") == "Name");
	CHECK(control("#visibility-configuration-name", "help") ==
		app.appUi().strings().text("help.dialog.visibilityConfiguration.name"));
	CHECK(control("#visibility-configuration-ok", "help") ==
		app.appUi().strings().text("help.dialog.visibilityConfiguration.ok"));
	app.ui().text(std::nullopt, "No Bass");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return configurations().size() == 1; }));
	CHECK(configurations().at(0) == Json{{"name", "No Bass"}, {"hidden", {bass.track}}});
	REQUIRE(app.waitUntil([&] { return text() == "No Bass"; }));

	// A change shows with an asterisk; Update Configuration takes it.
	app.call("trackVisibility.set", {{"hidden", {guitar.track, bass.track}}});
	REQUIRE(app.waitUntil([&] { return text() == "No Bass *"; }));
	choose("menuitem[visibility-configuration=update]");
	REQUIRE(app.waitUntil([&] { return configurations().at(0).at("hidden") == Json{guitar.track, bass.track}; }));
	REQUIRE(app.waitUntil([&] { return text() == "No Bass"; }));

	// Choosing a configuration from the menu applies it.
	app.call("trackVisibility.set",
		{{"configurations", {configurations().at(0), {{"name", "All"}, {"hidden", Json::array()}}}},
			{"configuration", "All"}});
	REQUIRE(app.waitUntil([&] { return text() == "All"; }));
	choose("menuitem[configuration=\"No Bass\"]");
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track, bass.track}; }));

	// Rename Configuration only renames the active one, also while it is modified; Delete Configuration deletes it.
	app.call("trackVisibility.set", {{"hidden", {bass.track}}});
	REQUIRE(app.waitUntil([&] { return text() == "No Bass *"; }));
	choose("menuitem[visibility-configuration=rename]");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#visibility-configuration-name").size() == 1; }));
	CHECK(elements(app, std::nullopt, "#visibility-configuration-title").at(0).value("text", "") ==
		"Rename Configuration");
	CHECK(control("#visibility-configuration-name", "help") ==
		app.appUi().strings().text("help.dialog.renameConfiguration.name"));
	CHECK(control("#visibility-configuration-name", "help") !=
		app.appUi().strings().text("help.dialog.visibilityConfiguration.name"));
	CHECK(control("#visibility-configuration-ok", "help") ==
		app.appUi().strings().text("help.dialog.renameConfiguration.ok"));
	CHECK(control("#visibility-configuration-ok", "help") !=
		app.appUi().strings().text("help.dialog.visibilityConfiguration.ok"));
	CHECK(control("#visibility-configuration-cancel", "help") ==
		app.appUi().strings().text("help.dialog.renameConfiguration.cancel"));
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Nothing");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return configurations().at(0).at("name") == "Nothing"; }));
	REQUIRE(app.waitUntil([&] { return text() == "Nothing *"; }));
	CHECK(hidden(app) == Json{bass.track});
	CHECK(configurations().at(0).at("hidden") == Json{guitar.track, bass.track});
	choose("menuitem[visibility-configuration=delete]");
	REQUIRE(app.waitUntil([&] { return configurations().size() == 1; }));
	CHECK(configurations().at(0).at("name") == "All");
	REQUIRE(app.waitUntil([&] { return text() == "Configurations"; }));
}

TEST_CASE("the Track page keeps working after a hidden track is removed", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	app.appUi().docking().open("visibility");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 2; }));
	click(app, std::nullopt, item(bass.track));
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{bass.track}; }));

	// Undoing its addition removes the hidden track; the next click mustn't send its id, which the engine refuses.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 1; }));
	click(app, std::nullopt, item(guitar.track));
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track}; }));

	// A frame can take project.get's answer after the undo before trackVisibility.get's, with the visibility from
	// before it still in hand (#907, #1366): an event with that visibility stands in for it here. The click sends only
	// the tracks that are there.
	app.engine().registerCommand({"test.staleVisibility", 1, "Announces the track visibility from before the undo.",
									 engine::CommandInfo{}.parameters, Json::object(), false},
		[gone = bass.track](engine::CommandContext& context)
		{
			context.emit("trackVisibility.changed",
				{{"hidden", {gone}}, {"hiddenTypes", Json::array()}, {"sync", ""},
					{"configurations", Json::array()}, {"configuration", ""}, {"modified", false}});
			return Json::object();
		});
	app.call("trackVisibility.set", {{"hidden", Json::array()}});
	app.call("test.staleVisibility");
	app.shell().step(std::chrono::milliseconds(0));
	click(app, std::nullopt, item(guitar.track));
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track}; }));
}

// #1475: what Update, Delete, Add and Rename Configuration send leaves out the tracks that are gone too, with a
// visibility from before the undo still in hand, which an event stands in for as above.
TEST_CASE("the configuration commands send only the tracks that are there", "[ui]")
{
	test::UiApp app({1200, 700});
	app.setDpRatio(0.8F);
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	app.appUi().docking().open("visibility");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 2; }));
	app.call("history.undo"); // removes Bass
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 1; }));
	const auto configurations = [&app] { return app.call("trackVisibility.get").at("configurations"); };
	const auto choose = [&app](const std::string& selector)
	{
		click(app, std::nullopt, "#track-visibility-configurations");
		click(app, std::nullopt, "#track-visibility-configurations-menu " + selector);
	};
	const auto name = [&app](const std::string& text)
	{
		REQUIRE(
			app.waitUntil([&] { return elements(app, std::nullopt, "#visibility-configuration-name").size() == 1; }));
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.ui().key(std::nullopt, "Enter");
	};
	// Each configuration and the tracks hidden with the gone track, after what the engine announced.
	Json stale;
	app.engine().registerCommand({"test.staleVisibility", 1, "Announces the track visibility from before the undo.",
									 engine::CommandInfo{}.parameters, Json::object(), false},
		[&stale](engine::CommandContext& context)
		{
			context.emit("trackVisibility.changed", stale);
			return Json::object();
		});
	const auto announceStale = [&]
	{
		const Json visibility = app.call("trackVisibility.get");
		stale = visibility;
		stale["hidden"] = {guitar.track, bass.track};
		for (Json& configuration : stale.at("configurations"))
			configuration["hidden"] = {guitar.track, bass.track};
		stale["modified"] = true;
		app.call("test.staleVisibility");
		app.shell().step(std::chrono::milliseconds(0));
	};
	app.call("trackVisibility.set",
		{{"configurations",
			 {{{"name", "One"}, {"hidden", Json::array()}}, {{"name", "Two"}, {"hidden", Json::array()}}}},
			{"configuration", "One"}});

	// Update Configuration.
	announceStale();
	choose("menuitem[visibility-configuration=update]");
	CHECK(app.waitUntil([&] { return configurations().at(0).at("hidden") == Json{guitar.track}; }));
	CHECK(configurations().at(1).at("hidden") == Json{guitar.track});

	// Add Configuration.
	announceStale();
	choose("menuitem[visibility-configuration=add]");
	name("Three");
	CHECK(app.waitUntil([&] { return configurations().size() == 3; }));
	CHECK(app.call("trackVisibility.get").at("configuration") == "Three");
	CHECK(hidden(app) == Json{guitar.track});

	// Rename Configuration.
	announceStale();
	choose("menuitem[visibility-configuration=rename]");
	name("Four");
	CHECK(app.waitUntil([&] { return configurations().back().at("name") == "Four"; }));

	// Delete Configuration.
	announceStale();
	choose("menuitem[visibility-configuration=delete]");
	CHECK(app.waitUntil([&] { return configurations().size() == 2; }));
}

// #906: a name that trackVisibility.set would refuse keeps the dialog open with the reason.
TEST_CASE("the configuration name dialog stays open for a name that is taken or empty", "[ui]")
{
	test::UiApp app({1200, 700});
	app.setDpRatio(0.8F);
	app.appUi().showProject();
	const auto configurations = [&app] { return app.call("trackVisibility.get").at("configurations"); };
	const auto choose = [&app](const std::string& selector)
	{
		click(app, std::nullopt, "#track-visibility-configurations");
		click(app, std::nullopt, "#track-visibility-configurations-menu " + selector);
	};
	const auto dialogOpen = [&app]
	{ return elements(app, std::nullopt, "#visibility-configuration-name").size() == 1; };
	const auto error = [&app]
	{ return elements(app, std::nullopt, "#visibility-configuration-error").at(0).value("text", ""); };
	app.call("trackVisibility.set",
		{{"configurations", {{{"name", "One"}, {"hidden", Json::array()}}}}, {"configuration", "One"}});
	REQUIRE(app.waitUntil([&] { return configurations().size() == 1; }));

	// Add Configuration with a name that is taken: the dialog stays open with the reason, and nothing is added.
	choose("menuitem[visibility-configuration=add]");
	REQUIRE(app.waitUntil(dialogOpen));
	app.ui().text(std::nullopt, "One");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return !error().empty(); }));
	CHECK_THAT(error(), Catch::Matchers::ContainsSubstring("One"));
	CHECK(dialogOpen());
	CHECK(configurations().size() == 1);

	// With a name of its own it closes and adds the configuration.
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Two");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return configurations().size() == 2; }));
	REQUIRE(app.waitUntil([&] { return !dialogOpen(); }));

	// Rename Configuration to the other's name stays open too; to its own it closes and changes nothing, not even which
	// tracks the active one hides on their own inside its folders, as Update Configuration would (#1759): Two hides
	// Drums only with its folder, though hidden holds Drums on its own.
	REQUIRE(app.waitUntil([&] { return configurations().at(1).at("name") == "Two"; }));
	const uint64_t folder = app.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t drums = app.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}})
							   .at("track")
							   .at("id")
							   .get<uint64_t>();
	Json both = {folder, drums};
	std::sort(both.begin(), both.end());
	app.call("trackVisibility.set", {{"hidden", {drums}}});
	app.call("trackVisibility.set", {{"hidden", both}});
	app.call("trackVisibility.set",
		{{"configurations", {{{"name", "One"}, {"hidden", Json::array()}}, {{"name", "Two"}, {"hidden", {folder}}}}},
			{"configuration", "Two"}, {"hidden", both}});
	REQUIRE(app.call("trackVisibility.get").at("modified") == false);
	choose("menuitem[visibility-configuration=rename]");
	REQUIRE(app.waitUntil(dialogOpen));
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "One");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return !error().empty(); }));
	CHECK(dialogOpen());
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Two");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return !dialogOpen(); }));
	CHECK(configurations().at(1).at("name") == "Two");

	// A name that is empty keeps it open as well; Cancel closes it without a change.
	choose("menuitem[visibility-configuration=add]");
	REQUIRE(app.waitUntil(dialogOpen));
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&] { return !error().empty(); }));
	CHECK(dialogOpen());
	app.ui().key(std::nullopt, "Escape");
	REQUIRE(app.waitUntil([&] { return !dialogOpen(); }));
	CHECK(configurations().size() == 2);
	app.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	CHECK(configurations().at(1).at("hidden") == Json{folder});
}

// #906: the Track page indents tracks by their folder level, however deep the folders nest.
TEST_CASE("the Track page indents tracks by their folder level, however deep", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	// Five folders, one in the next, and a track in the last: the levels 0 to 5.
	std::vector<uint64_t> folders;
	uint64_t parent = 0;
	for (int depth = 1; depth <= 5; ++depth)
	{
		Json parameters = {{"type", "folder"}, {"name", "Folder " + std::to_string(depth)}};
		if (parent != 0)
		{
			parameters["parent"] = parent;
			parameters["index"] = 0;
		}
		parent = app.call("track.add", parameters).at("track").at("id").get<uint64_t>();
		folders.push_back(parent);
	}
	const uint64_t deep = app.call("track.add", {{"type", "audio"}, {"name", "Deep"}, {"parent", parent}, {"index", 0}})
							  .at("track")
							  .at("id")
							  .get<uint64_t>();
	app.appUi().docking().open("visibility");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, ".track-visibility-item").size() == 6; }));
	const auto indent = [&app](uint64_t track)
	{
		const Json found = elements(app, std::nullopt, item(track) + " .track-visibility-indent");
		return found.empty() ? 0.0 : found.at(0).at("box").at("width").get<double>();
	};
	CHECK(indent(folders.at(0)) == 0.0); // the top level has no indent
	double previous = 0.0;
	for (const uint64_t track : std::vector<uint64_t>(folders.begin() + 1, folders.end()))
	{
		CHECK(indent(track) > previous);
		previous = indent(track);
	}
	CHECK(indent(deep) > previous);
	// The levels step alike: the deepest track indents five times as much as the first folder's track.
	CHECK(std::abs(indent(deep) - (5.0 * indent(folders.at(1)))) <= 1.0);
}

// Set Track Type Filter above the track list (reference manual pp. 58, 67-68): a check per track type of the project,
// named as the Add Track dialog names the type, the button shows that a type is hidden, Ctrl-click clears it, and the
// Number of Visible Tracks follows.
TEST_CASE("the track type filter above the track list hides the types it unchecks", "[ui]")
{
	// A main window of CI's size: the two buttons take a button's room of the track list's header, so that the count
	// shows there too.
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "instrument", "Keys");
	const Added pad = addTrack(app, "midi", "Pad");
	const auto count = [&app] { return elements(app, std::nullopt, "#visible-track-count").at(0).value("text", ""); };
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, row(guitar.track)).size() == 1; }));
	REQUIRE(app.waitUntil([&] { return count() == "3 of 3"; }));
	CHECK(!has(app, std::nullopt, "#track-type-filter", "checked"));

	// A check per track type the project has, checked while that type shows, each named for the filter rather than with
	// the trackType.* words, which read "audio", "midi" and "rackInstrument" in the middle of a sentence.
	click(app, std::nullopt, "#track-type-filter");
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "#track-type-filter-menu menuitem").size() == 3; }));
	CHECK(has(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=audio]", "checked"));
	CHECK(has(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=instrument]", "checked"));
	CHECK(has(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=midi]", "checked"));
	const auto itemText = [&app](const std::string& type)
	{ return elements(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=" + type + "]")
			  .at(0)
			  .value("text", ""); };
	CHECK(itemText("audio") == "Audio");
	CHECK(itemText("instrument") == "Instrument");
	CHECK(itemText("midi") == "MIDI");

	// Unchecking a type hides its tracks, the button shows it, and the number follows.
	click(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=audio]");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, row(keys.track), "filtered"));
	CHECK(!has(app, std::nullopt, row(pad.track), "filtered"));
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, "#track-type-filter", "checked"); }));
	CHECK(!has(app, std::nullopt, "#track-type-filter-menu menuitem[track-type=audio]", "checked"));
	REQUIRE(app.waitUntil([&] { return count() == "2 of 3"; }));
	// The engine has it, and it isn't a visibility change of the tracks.
	CHECK(app.call("trackVisibility.get").at("hiddenTypes") == Json{"audio"});
	CHECK(hidden(app).empty());

	// Ctrl-click clears the filter.
	click(app, std::nullopt, "#track-type-filter", {"ctrl"});
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, "#track-type-filter", "checked"));
	REQUIRE(app.waitUntil([&] { return count() == "3 of 3"; }));
	CHECK(app.call("trackVisibility.get").at("hiddenTypes").empty());

	// Cmd-click clears it as well, as the editors' keys do on macOS.
	app.call("trackVisibility.set", {{"hiddenTypes", {"audio"}}});
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));
	click(app, std::nullopt, "#track-type-filter", {"meta"});
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(app.call("trackVisibility.get").at("hiddenTypes").empty());
}

// Set Track Visibility Agents above the track list (reference manual pp. 67-68, 456-457): the agents that hide tracks
// by a rule, and Undo and Redo Visibility Change.
TEST_CASE("the track visibility agents hide the tracks they pick and undo their change", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added keys = addTrack(app, "instrument", "Keys");
	app.call("midiPart.add", {{"track", keys.track}, {"position", 0}, {"length", 6881280}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, row(guitar.track)).size() == 1; }));
	const auto choose = [&app](const std::string& agent)
	{
		click(app, std::nullopt, "#track-visibility-agents");
		click(app, std::nullopt, "#track-visibility-agents-menu menuitem[agent=" + agent + "]");
	};

	// Show Tracks with Data hides the track without events or parts.
	choose("data-all");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, row(keys.track), "filtered"));
	CHECK(hidden(app) == Json{guitar.track});

	// Undo Visibility Change takes it back, Redo Visibility Change does it again.
	choose("undo");
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(hidden(app).empty());
	choose("redo");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));

	// Hide Selected Tracks takes the track list's selection: the click on a row's name selects it.
	choose("undo");
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	click(app, std::nullopt, row(guitar.track));
	choose("hideSelected");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, row(keys.track), "filtered"));

	// Show All Tracks shows every one, and Show Only Selected Tracks keeps the selected only.
	choose("showAll");
	REQUIRE(app.waitUntil([&] { return !has(app, std::nullopt, row(guitar.track), "filtered"); }));
	CHECK(hidden(app).empty());
	choose("showSelected");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(keys.track), "filtered"); }));
	CHECK(!has(app, std::nullopt, row(guitar.track), "filtered"));
}

// Move Configuration to Position (reference manual pp. 455-457) and the key commands for the first eight
// configurations.
TEST_CASE("a moved configuration is applied by the key command of its position", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.8F); // the toolbar has room at CI's 1024 pixel wide window too
	app.appUi().showProject();
	const Added guitar = addTrack(app, "audio", "Guitar");
	const Added bass = addTrack(app, "audio", "Bass");
	const auto configurations = [&app] { return app.call("trackVisibility.get").at("configurations"); };
	app.call("trackVisibility.set",
		{{"configurations",
			 {{{"name", "One"}, {"hidden", {bass.track}}}, {{"name", "Two"}, {"hidden", {guitar.track}}}}},
			{"configuration", "One"}});
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{bass.track}; }));

	// Move Configuration to Position offers a position per configuration while two or more exist (p. 455); its
	// positions sit in the submenu that opens as the mouse rests on it.
	click(app, std::nullopt, "#track-visibility-configurations");
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, std::nullopt, "#track-visibility-configurations-menu menuitem[configuration-position]")
					   .size() == 2;
		}));
	// The item's text comes with the positions of its submenu.
	const std::string move = elements(app, std::nullopt, "#track-visibility-move").at(0).value("text", "");
	CHECK(move.rfind("Move Configuration to Position", 0) == 0);

	// A click on a position in the submenu moves the active configuration there, which the key commands then follow.
	app.ui().move(std::nullopt, {"#track-visibility-move", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(
				app, std::nullopt, "#track-visibility-configurations-menu menuitem[configuration-position=\"2\"]");
			return !found.empty() && found.at(0).value("visible", false);
		}));
	click(app, std::nullopt, "#track-visibility-configurations-menu menuitem[configuration-position=\"2\"]");
	REQUIRE(app.waitUntil([&] { return configurations().at(0).at("name") == "Two"; }));
	CHECK(configurations().at(1).at("name") == "One");
	CHECK(app.call("trackVisibility.get").at("configuration") == "One");
	CHECK(hidden(app) == Json{bass.track}); // moving a configuration changes no track

	// The key command of a position applies the configuration there (p. 457). The commands for the first eight
	// positions come with no keys of their own, since Mod+Alt with a digit types a character on many keyboards: the
	// user gives them some.
	app.call("settings.set",
		{{"key", "ui.keyCommands"},
			{"value",
				{{{"command", "trackVisibility.set"},
					 {"parameters", {{"configurationPosition", 1}}},
					 {"keys", {"Mod+Alt+1"}}},
					{{"command", "trackVisibility.set"},
						{"parameters", {{"configurationPosition", 2}}},
						{"keys", {"Mod+Alt+2"}}},
					{{"command", "trackVisibility.set"},
						{"parameters", {{"configurationPosition", 3}}},
						{"keys", {"Mod+Alt+3"}}}}}});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(std::nullopt, "Mod+Alt+1");
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{guitar.track}; }));
	CHECK(app.call("trackVisibility.get").at("configuration") == "Two");
	REQUIRE(app.waitUntil([&] { return has(app, std::nullopt, row(guitar.track), "filtered"); }));
	app.ui().key(std::nullopt, "Mod+Alt+2");
	REQUIRE(app.waitUntil([&] { return hidden(app) == Json{bass.track}; }));
	// A position beyond the list changes nothing.
	app.ui().key(std::nullopt, "Mod+Alt+3");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(hidden(app) == Json{bass.track});
	CHECK(app.call("trackVisibility.get").at("configuration") == "One");
}
