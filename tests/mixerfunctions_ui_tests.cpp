// SPDX-License-Identifier: GPL-3.0-or-later
// The mixer Functions menu's Scroll to Selected Channel, Reset Mixer Channels and Save and Load Selected Channels
// (#542, docs/features/mixer-window.md, reference manual pp. 461-463), driven with ui::Automation as MCP's UI tools
// drive them. tests/mixerfunctions_tests.cpp checks the engine commands behind them.
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/mixer.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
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

	Json element(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		REQUIRE(found.size() == 1);
		return found.at(0);
	}

	void click(test::UiApp& app, Window window, const std::string& selector, int count = 1)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool has(const Json& element, const std::string& name)
	{
		const Json names = element.value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	bool disabled(test::UiApp& app, Window window, const std::string& selector)
	{
		return element(app, window, selector).value("attributes", Json::object()).contains("disabled");
	}

	std::string strip(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "]";
	}

	// The channels the strips show, in order.
	std::vector<uint64_t> strips(test::UiApp& app, Window window)
	{
		std::vector<uint64_t> ids;
		for (const Json& each : elements(app, window, ".mixer-channel"))
			ids.push_back(std::stoull(each.at("attributes").at("channel").get<std::string>()));
		return ids;
	}

	// The selected channels, in the mixer's order.
	std::vector<uint64_t> selected(test::UiApp& app, Window window)
	{
		std::vector<uint64_t> ids;
		for (const Json& each : elements(app, window, ".mixer-channel.selected"))
			ids.push_back(std::stoull(each.at("attributes").at("channel").get<std::string>()));
		return ids;
	}

	Json channelJson(test::UiApp& app, uint64_t channel)
	{
		const Json project = app.call("project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each;
		FAIL("no channel " << channel);
	}

	double volume(test::UiApp& app, uint64_t channel)
	{
		return channelJson(app, channel).at("volume").get<double>();
	}

	struct Mixer
	{
		Window window;
		uint64_t guitar = 0; // the channels of two audio tracks
		uint64_t bass = 0;
	};

	Mixer openMixer(test::UiApp& app)
	{
		app.appUi().showProject();
		Mixer mixer;
		mixer.guitar =
			app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}}).at("channel").at("id").get<uint64_t>();
		mixer.bass =
			app.call("track.add", {{"type", "audio"}, {"name", "Bass"}}).at("channel").at("id").get<uint64_t>();
		app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
		mixer.window = app.appUi().mixerWindow(1);
		REQUIRE(app.waitUntil([&] { return strips(app, mixer.window).size() == 4; }));
		return mixer;
	}

	void openFunctions(test::UiApp& app, Window window)
	{
		click(app, window, "#mixer-functions");
		REQUIRE(app.waitUntil([&] { return has(element(app, window, "#mixer-functions-menu"), "open"); }));
	}

	// Answers the file dialog that is open with a file.
	void answerFileDialog(test::UiApp& app, const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the Functions menu's Scroll to Selected Channel follows the setting and displays a channel picked on the "
		  "Visibility tab",
	"[ui]")
{
	test::UiApp app({1600, 700}); // wide enough for the toolbar with the left zone open
	const Mixer mixer = openMixer(app);
	const std::string item = "#mixer-functions-menu menuitem[function=scrollToSelected]";

	// Off by default: the menu item is unchecked, and the setting says so.
	CHECK(app.call("settings.get", {{"key", "mixer.scrollToSelectedChannel"}}).at("value") == false);
	CHECK(!has(element(app, mixer.window, item), "checked"));

	// The Visibility tab (p. 442) hides a channel; while the option is off, that selects nothing.
	app.appUi().docking().setVisible("mixer1", "left", true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, ".mixer-visibility-item").size() == 4; }));
	click(app, mixer.window, ".mixer-visibility-item[visibility=" + std::to_string(mixer.bass) + "]");
	REQUIRE(app.waitUntil([&] { return strips(app, mixer.window).size() == 3; }));
	CHECK(selected(app, mixer.window).empty());
	app.appUi().docking().setVisible("mixer1", "left", false);
	app.shell().step(std::chrono::milliseconds(0));

	// Turning the option on checks the item and saves the setting.
	openFunctions(app, mixer.window);
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil(
		[&] { return app.call("settings.get", {{"key", "mixer.scrollToSelectedChannel"}}).at("value") == true; }));
	REQUIRE(app.waitUntil([&] { return has(element(app, mixer.window, item), "checked"); }));

	// Now picking the hidden channel on the Visibility tab displays it in the fader section and selects it (p. 461).
	app.appUi().docking().setVisible("mixer1", "left", true);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return elements(app, mixer.window, ".mixer-visibility-item").size() == 4; }));
	// Hiding a shown channel leaves the selection as it was: only showing one selects it.
	click(app, mixer.window, ".mixer-visibility-item[visibility=" + std::to_string(mixer.guitar) + "]");
	REQUIRE(app.waitUntil([&] { return strips(app, mixer.window).size() == 2; }));
	CHECK(selected(app, mixer.window).empty());
	click(app, mixer.window, ".mixer-visibility-item[visibility=" + std::to_string(mixer.bass) + "]");
	REQUIRE(app.waitUntil([&] { return strips(app, mixer.window).size() == 3; }));
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window) == std::vector<uint64_t>{mixer.bass}; }));
	CHECK(has(element(app, mixer.window, strip(mixer.bass)), "selected"));

	// The engine's settings.changed checks the item in another mixer window too.
	app.call("settings.set", {{"key", "mixer.scrollToSelectedChannel"}, {"value", false}});
	REQUIRE(app.waitUntil([&] { return !has(element(app, mixer.window, item), "checked"); }));
}

TEST_CASE("the Functions menu's EQ/Filter Transition switches the mode and follows the setting", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	const std::string items = "#mixer-functions-menu menuitem[submenu=eqTransition] ";
	const auto checked = [&](const std::string& selector)
	{ return element(app, mixer.window, selector).at("attributes").contains("checked"); };

	// Soft by default: its item is checked.
	CHECK(app.call("settings.get", {{"key", "audio.eqTransition"}}).at("value") == "soft");
	CHECK(checked(items + "menuitem[eq-transition=soft]"));
	CHECK(!checked(items + "menuitem[eq-transition=quick]"));

	// Picking Quick saves the setting and moves the check.
	openFunctions(app, mixer.window);
	app.ui().move(mixer.window, {"#mixer-functions-menu menuitem[submenu=eqTransition]", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, mixer.window, items + "menuitem[eq-transition=quick]");
	REQUIRE(app.waitUntil(
		[&] { return app.call("settings.get", {{"key", "audio.eqTransition"}}).at("value") == "quick"; }));
	REQUIRE(app.waitUntil([&] { return checked(items + "menuitem[eq-transition=quick]"); }));
	CHECK(!checked(items + "menuitem[eq-transition=soft]"));

	// A change from the engine checks the item too.
	app.call("settings.set", {{"key", "audio.eqTransition"}, {"value", "soft"}});
	REQUIRE(app.waitUntil([&] { return checked(items + "menuitem[eq-transition=soft]"); }));
	CHECK(!checked(items + "menuitem[eq-transition=quick]"));

	// Clicking the one that is set keeps its mark.
	openFunctions(app, mixer.window);
	app.ui().move(mixer.window, {"#mixer-functions-menu menuitem[submenu=eqTransition]", 0, std::nullopt});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, mixer.window, items + "menuitem[eq-transition=soft]");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(checked(items + "menuitem[eq-transition=soft]"));
	CHECK(!checked(items + "menuitem[eq-transition=quick]"));
	CHECK(app.call("settings.get", {{"key", "audio.eqTransition"}}).at("value") == "soft");
}

TEST_CASE("the Functions menu's Reset Mixer Channels resets the selected channels, or all without a selection", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	const std::string item = "#mixer-functions-menu menuitem[function=resetChannels]";
	app.call("channel.set",
		{{"channel", mixer.guitar}, {"volume", -6.0}, {"pan", -0.5}, {"mute", true},
			{"eq", {{"bands", {{{"band", 1}, {"on", true}, {"gain", 4.0}}}}}}});
	app.call("plugin.insert", {{"channel", mixer.guitar}, {"plugin", "builtin:eq"}});
	app.call("channel.set", {{"channel", mixer.bass}, {"volume", -3.0}, {"mute", true}});

	// Selecting the guitar's strip, the menu item resets it alone, in one undo step (p. 462).
	click(app, mixer.window, strip(mixer.guitar) + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window) == std::vector<uint64_t>{mixer.guitar}; }));
	openFunctions(app, mixer.window);
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json channel = channelJson(app, mixer.guitar);
			return channel.at("volume") == 0.0 && channel.at("pan") == 0.0 && channel.at("mute") == false &&
				channel.at("eq").at("bands").at(0).at("gain") == 0.0 &&
				app.call("plugin.list", {{"channel", mixer.guitar}}).at("slots").empty();
		}));
	CHECK(volume(app, mixer.bass) == -3.0);
	CHECK(channelJson(app, mixer.bass).at("mute") == true);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == -6.0; }));
	CHECK(channelJson(app, mixer.guitar).at("mute") == true);
	CHECK(app.call("plugin.list", {{"channel", mixer.guitar}}).at("slots").size() == 1);

	// Without a selection, it resets every channel (p. 462).
	app.ui().click(mixer.window, {".mixer-channels", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window).empty(); }));
	openFunctions(app, mixer.window);
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0 && volume(app, mixer.bass) == 0.0; }));
	CHECK(channelJson(app, mixer.bass).at("mute") == false);
	CHECK(channelJson(app, mixer.guitar).at("pan") == 0.0);
}

TEST_CASE("the Functions menu's Direct Routing: Summing Mode switches the selected channels in one undo step", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	const std::string item = "#mixer-functions-menu menuitem[function=summing]";
	const auto summing = [&](uint64_t channel) { return channelJson(app, channel).at("directRouting").at("summing"); };

	// Disabled while nothing is selected.
	openFunctions(app, mixer.window);
	CHECK(element(app, mixer.window, item).at("attributes").contains("disabled"));
	app.ui().key(mixer.window, "Escape");

	click(app, mixer.window, strip(mixer.guitar) + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window) == std::vector<uint64_t>{mixer.guitar}; }));
	openFunctions(app, mixer.window);
	CHECK(!element(app, mixer.window, item).at("attributes").contains("disabled"));
	CHECK(!has(element(app, mixer.window, item), "checked"));
	const int64_t before = app.call("history.get").at("position").get<int64_t>();
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil([&] { return summing(mixer.guitar) == true; }));
	CHECK(summing(mixer.bass) == false);

	// With both selected, one choice sums both (p. 494); the item is checked only while all selected channels sum.
	app.ui().click(mixer.window, {strip(mixer.bass) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left,
		1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window).size() == 2; }));
	openFunctions(app, mixer.window);
	CHECK(!has(element(app, mixer.window, item), "checked"));
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil([&] { return summing(mixer.bass) == true; }));
	CHECK(summing(mixer.guitar) == true);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before + 2);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return summing(mixer.bass) == false; }));
	CHECK(summing(mixer.guitar) == true);

	// A selected output bus sums with them (bus.set), in the same undo step.
	uint64_t main = 0;
	const Json busses = app.call("project.get").at("busses");
	for (const Json& bus : busses)
		if (bus.at("mainMix") == true)
			main = bus.at("id").get<uint64_t>();
	REQUIRE(main != 0);
	const auto busSumming = [&]
	{
		const Json now = app.call("project.get").at("busses");
		for (const Json& bus : now)
			if (bus.at("id") == main)
				return bus.at("directRouting").at("summing").get<bool>();
		return false;
	};
	app.ui().click(
		mixer.window, {strip(main) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(app.waitUntil([&] { return selected(app, mixer.window).size() == 3; }));
	openFunctions(app, mixer.window);
	CHECK(!has(element(app, mixer.window, item), "checked"));
	click(app, mixer.window, item);
	REQUIRE(app.waitUntil([&] { return busSumming(); }));
	CHECK(summing(mixer.guitar) == true);
	CHECK(summing(mixer.bass) == true);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return !busSumming(); }));
	CHECK(summing(mixer.bass) == false);
	CHECK(summing(mixer.guitar) == true);
}

TEST_CASE("the Functions menu's Save and Load Selected Channels keep the selected channels' settings in a file", "[ui]")
{
	test::UiApp app({1200, 700});
	const Mixer mixer = openMixer(app);
	const std::string save = "#mixer-functions-menu menuitem[function=saveChannels]";
	const std::string load = "#mixer-functions-menu menuitem[function=loadChannels]";
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", -6.0}, {"pan", -0.5}, {"pre", {{"gain", 3.0}}}});
	app.call("plugin.insert", {{"channel", mixer.guitar}, {"plugin", "builtin:eq"}});
	app.call("channel.set", {{"channel", mixer.bass}, {"volume", -3.0}});

	// Without a selected channel that has settings, the items are disabled (p. 462).
	openFunctions(app, mixer.window);
	CHECK(disabled(app, mixer.window, save));
	CHECK(disabled(app, mixer.window, load));
	app.ui().key(mixer.window, "Escape");

	// Select both strips: a click, then Ctrl-click.
	click(app, mixer.window, strip(mixer.guitar) + " .mixer-channel-name");
	app.ui().click(mixer.window, {strip(mixer.bass) + " .mixer-channel-name", 0, std::nullopt}, ui::MouseButton::Left,
		1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(
		app.waitUntil([&] { return selected(app, mixer.window) == std::vector<uint64_t>{mixer.guitar, mixer.bass}; }));
	openFunctions(app, mixer.window);
	CHECK(!disabled(app, mixer.window, save));
	CHECK(!disabled(app, mixer.window, load));

	// Save Selected Channels (pp. 462-463) opens the save file dialog in the mixer's window.
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "channels.mcs";
	click(app, mixer.window, save);
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Save);
	answerFileDialog(app, file);
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(file); }));

	// Everything changes, then Load Selected Channels gives it back, applied to the selected channels in order.
	app.call("channel.set", {{"channel", mixer.guitar}, {"volume", 0.0}, {"pan", 0.0}, {"pre", {{"gain", 0.0}}}});
	app.call(
		"plugin.remove", {{"slot", app.call("plugin.list", {{"channel", mixer.guitar}}).at("slots").at(0).at("id")}});
	app.call("channel.set", {{"channel", mixer.bass}, {"volume", 0.0}});
	openFunctions(app, mixer.window);
	click(app, mixer.window, load);
	REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
	CHECK(app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Open);
	answerFileDialog(app, file);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json channel = channelJson(app, mixer.guitar);
			return channel.at("volume") == -6.0 && channel.at("pan") == -0.5 && channel.at("pre").at("gain") == 3.0 &&
				app.call("plugin.list", {{"channel", mixer.guitar}}).at("slots").size() == 1;
		}));
	CHECK(volume(app, mixer.bass) == -3.0);
	// One undo step takes the load back.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return volume(app, mixer.guitar) == 0.0 && volume(app, mixer.bass) == 0.0; }));
	CHECK(app.call("plugin.list", {{"channel", mixer.guitar}}).at("slots").empty());
}
