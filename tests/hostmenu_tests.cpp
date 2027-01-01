// SPDX-License-Identifier: GPL-3.0-or-later
// The engine's side of plugin host menus (#2741, docs/plugin-api.md): GNUbase's parameter menu (automation, Remote
// Control Editor, quick controls) and the plugin's own entries, through a plugin in a host process in every hosting
// mode.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/hostmenu.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "platform/process.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::waitForPlugin;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	template <typename Condition>
	bool until(Condition condition, std::chrono::milliseconds timeout = gnubase::test::g_waitTimeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return false;
	}

	Json pluginTarget(ObjectId slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}

	Json advertised(Client& client, ObjectId channel, ObjectId slot, uint32_t parameter)
	{
		const Json parameters = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
		for (const Json& each : parameters)
			if (each.at("target").at("type") == "plugin" && each.at("target").at("slot") == slot &&
				each.at("target").at("parameter") == parameter)
				return each;
		return Json();
	}

	std::optional<Json> laneOf(Client& client, ObjectId slot, uint32_t parameter)
	{
		const Json automation = run(client, "project.get").at("automation");
		for (const Json& lane : automation)
			if (lane.at("target").at("type") == "plugin" && lane.at("target").at("slot") == slot &&
				lane.at("target").at("parameter") == parameter)
				return lane;
		return std::nullopt;
	}

	std::optional<Json> quickControl(Client& client, ObjectId track, size_t slot)
	{
		const Json slots = run(client, "quickControl.list", {{"track", track}}).at("quickControls");
		if (slot >= slots.size())
			return std::nullopt;
		return slots.at(slot);
	}

	const Json* itemWith(const Json& items, const std::string& key, const Json& value)
	{
		for (const Json& item : items)
			if (item.contains(key) && item.at(key) == value)
				return &item;
		return nullptr;
	}

	uint32_t popupOf(const Json& data)
	{
		return static_cast<uint32_t>(data.at("popup").get<uint64_t>());
	}
}

TEST_CASE("the host's plugin menu and its entries work in every hosting mode", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	gnubase::plugin::remote::Deadlines patient;
	patient.realtimeMinimum = patient.offline;
	patient.realtimeMaximum = patient.offline;
	manager.setDeadlines(patient);
	const gnubase::test::TempDir dir;
	const std::filesystem::path pluginFile = dir.path() / "hostmenu.test";
	std::ofstream(pluginFile, std::ios::binary | std::ios::trunc) << "plugin";
	run(client, "plugins.scan", {{"paths", Json::array({pluginFile.u8string()})}, {"timeout", 30000}});
	REQUIRE(gnubase::test::waitForEvent(client, "plugins.scanned").has_value());
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "test:hostmenu"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	waitForPlugin(client, slot);
	REQUIRE(until([&] { return !advertised(client, channel, slot, 3).is_null(); }));
	REQUIRE(until([&] { return !advertised(client, channel, slot, 2).is_null(); }));
	// While the slot is off, its plugin gets parameter changes on its main thread through a flush.
	run(client, "plugin.set", {{"slot", slot}, {"active", false}});
	waitForPlugin(client, slot, "inactive");

	uint32_t askSequence = 0;
	const auto ask = [&](int action)
	{
		const double value = action + 10.0 * static_cast<double>(++askSequence);
		run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slot, 1)}, {"value", value}});
	};
	const auto resultText = [&]
	{
		const Result result = client.call("parameter.get", {{"channel", channel}, {"target", pluginTarget(slot, 2)}});
		if (!result.ok() || !result.value.contains("parameter"))
			return std::string();
		return result.value.at("parameter").value("text", std::string());
	};
	const auto waitResult = [&](const std::string& part)
	{
		INFO(part << " in " << resultText());
		REQUIRE(until([&] { return resultText().find(part) != std::string::npos; }));
	};

	for (const plugins::HostingMode mode : {plugins::HostingMode::PerVendor, plugins::HostingMode::Shared,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		if (manager.mode() != mode)
			REQUIRE(manager.setMode(mode).get().empty());
		REQUIRE(until(
			[&]
			{
				const std::string status =
					run(client, "plugin.get", {{"slot", slot}}).at("slot").at("status").get<std::string>();
				return status == "inactive" || status == "active";
			}));
		if (const auto lane = laneOf(client, slot, 3))
			run(client, "automationLane.remove", {{"lane", lane->at("id")}});
		run(client, "quickControl.clear", {{"track", track}});

		// GNUbase's menu for Gain: read and write automation, the Remote Control Editor, and adding it to quick
		// controls, with the eight slots as a submenu.
		ask(1);
		waitResult("populate 16/12/0/0");

		ask(2);
		REQUIRE(until(
			[&]
			{
				const auto lane = laneOf(client, slot, 3);
				return lane && lane->at("read") == true && lane->at("write") == false;
			}));
		ask(2);
		REQUIRE(until(
			[&]
			{
				const auto lane = laneOf(client, slot, 3);
				return lane && lane->at("read") == false && lane->at("write") == false;
			}));
		ask(3);
		REQUIRE(until(
			[&]
			{
				const auto lane = laneOf(client, slot, 3);
				return lane && lane->at("read") == false && lane->at("write") == true;
			}));
		ask(3);
		REQUIRE(until(
			[&]
			{
				const auto lane = laneOf(client, slot, 3);
				return lane && lane->at("write") == false;
			}));

		// Add to the next empty quick controls, twice, and to quick control 3.
		ask(4);
		REQUIRE(until(
			[&]
			{
				const auto control = quickControl(client, track, 0);
				return control && control->at("target") == pluginTarget(slot, 3);
			}));
		ask(4);
		REQUIRE(until(
			[&]
			{
				const auto control = quickControl(client, track, 1);
				return control && control->at("target") == pluginTarget(slot, 3);
			}));
		ask(5);
		REQUIRE(until(
			[&]
			{
				const auto control = quickControl(client, track, 2);
				return control && control->at("target") == pluginTarget(slot, 3);
			}));

		ask(6);
		const std::optional<Json> editorOpen = gnubase::test::waitForEvent(
			client, "remoteControlEditor.open", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(editorOpen.has_value());

		// The plugin pops GNUbase's menu up at the click.
		ask(7);
		const std::optional<Json> hostMenu = gnubase::test::waitForEvent(
			client, "plugin.hostMenu", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(hostMenu.has_value());
		CHECK(hostMenu->at("slot") == slot);
		CHECK(hostMenu->at("parameter") == 3);
		CHECK(hostMenu->at("x") == 12);
		CHECK(hostMenu->at("y") == 34);
		const uint32_t hostPopup = popupOf(*hostMenu);
		REQUIRE(hostPopup != 0);
		const Json& hostItems = hostMenu->at("items");
		REQUIRE(hostItems.size() == 16);
		for (const Json& item : hostItems)
			CHECK(item.at("plugin") == false);
		const Json* read = itemWith(hostItems, "string", "automation.read");
		REQUIRE(read != nullptr);
		CHECK(read->at("label") == "Read Automation");
		CHECK(read->at("action") == plugins::hostmenu::g_readAutomation);
		CHECK(read->at("checked") == false);
		CHECK(read->at("enabled") == true);
		const Json* write = itemWith(hostItems, "string", "automation.write");
		REQUIRE(write != nullptr);
		CHECK(write->at("label") == "Write Automation");
		CHECK(write->at("action") == plugins::hostmenu::g_writeAutomation);
		REQUIRE(itemWith(hostItems, "string", "inserts.remoteControlEditor") != nullptr);
		const Json* addQuick = itemWith(hostItems, "string", "inserts.addQuickControl");
		REQUIRE(addQuick != nullptr);
		CHECK(addQuick->at("label") == "Add \"Gain\" to Quick Controls");
		CHECK(addQuick->at("action") == plugins::hostmenu::g_addQuickControl);
		CHECK(addQuick->at("arguments").at("name") == "\"Gain\"");
		const Json* slotMenu = itemWith(hostItems, "string", "inserts.addQuickControlSlot");
		REQUIRE(slotMenu != nullptr);
		CHECK(slotMenu->at("kind") == "beginSubmenu");
		CHECK(slotMenu->at("label") == "Add \"Gain\" to Quick Controls Slot");
		for (uint32_t index = 0; index < 8; ++index)
		{
			const Json* control = itemWith(hostItems, "action", plugins::hostmenu::quickControlSlotAction(index));
			REQUIRE(control != nullptr);
			CHECK(control->at("string") == "inserts.quickControlSlot");
			CHECK(control->at("arguments").at("number") == std::to_string(index + 1));
		}
		CHECK(hostItems.back().at("kind") == "endSubmenu");

		run(client, "plugin.hostMenuClose", {{"slot", slot}, {"popup", hostPopup}});
		const std::optional<Json> closedHost = gnubase::test::waitForEvent(client, "plugin.hostMenuClosed",
			[slot, hostPopup](const Json& data) { return data.at("slot") == slot && popupOf(data) == hostPopup; });
		REQUIRE(closedHost.has_value());
		CHECK(closedHost->at("chosen") == false);
		CHECK(closedHost->at("action") == 0);

		// The plugin pops up GNUbase's menu with entries of its own below.
		ask(8);
		const std::optional<Json> withOwn = gnubase::test::waitForEvent(client, "plugin.hostMenu",
			[slot](const Json& data) { return data.at("slot") == slot && data.at("items").size() == 22; });
		REQUIRE(withOwn.has_value());
		const uint32_t ownPopup = popupOf(*withOwn);
		REQUIRE(ownPopup != 0);
		const Json& ownItems = withOwn->at("items");
		const Json* ownOne = itemWith(ownItems, "label", "Own One");
		REQUIRE(ownOne != nullptr);
		CHECK(ownOne->at("plugin") == true);
		CHECK(ownOne->at("action") == 5);
		CHECK(ownOne->at("enabled") == true);
		const Json* ownOff = itemWith(ownItems, "label", "Own Off");
		REQUIRE(ownOff != nullptr);
		CHECK(ownOff->at("plugin") == true);
		CHECK(ownOff->at("action") == 6);
		CHECK(ownOff->at("enabled") == false);
		const Json* ownMore = itemWith(ownItems, "label", "Own More");
		REQUIRE(ownMore != nullptr);
		CHECK(ownMore->at("kind") == "beginSubmenu");
		const Json* ownTwo = itemWith(ownItems, "label", "Own Two");
		REQUIRE(ownTwo != nullptr);
		CHECK(ownTwo->at("action") == 7);

		// Choosing one of the plugin's entries tells the plugin, with its action.
		const Json chosen = run(
			client, "plugin.hostMenuChoose", {{"slot", slot}, {"popup", ownPopup}, {"plugin", true}, {"action", 5}});
		CHECK(chosen.at("chosen") == true);
		const std::optional<Json> closedOwn = gnubase::test::waitForEvent(client, "plugin.hostMenuClosed",
			[slot, ownPopup](const Json& data) { return data.at("slot") == slot && popupOf(data) == ownPopup; });
		REQUIRE(closedOwn.has_value());
		CHECK(closedOwn->at("chosen") == true);
		CHECK(closedOwn->at("action") == 5);
		waitResult("p" + std::to_string(ownPopup) + " c1 a5");

		// An entry the plugin didn't enable closes the popup without a choice, and so does one that isn't offered.
		ask(8);
		const std::optional<Json> secondOwn = gnubase::test::waitForEvent(client, "plugin.hostMenu",
			[slot](const Json& data) { return data.at("slot") == slot && data.at("items").size() == 22; });
		REQUIRE(secondOwn.has_value());
		const uint32_t secondPopup = popupOf(*secondOwn);
		const Json refused = run(
			client, "plugin.hostMenuChoose", {{"slot", slot}, {"popup", secondPopup}, {"plugin", true}, {"action", 6}});
		CHECK(refused.at("chosen") == false);
		const std::optional<Json> closedRefused = gnubase::test::waitForEvent(client, "plugin.hostMenuClosed",
			[slot, secondPopup](const Json& data) { return data.at("slot") == slot && popupOf(data) == secondPopup; });
		REQUIRE(closedRefused.has_value());
		CHECK(closedRefused->at("chosen") == false);
		CHECK(closedRefused->at("action") == 0);

		// GNUbase runs its own entry itself, then tells the plugin that the popup closed without a choice.
		ask(8);
		const std::optional<Json> thirdOwn = gnubase::test::waitForEvent(client, "plugin.hostMenu",
			[slot](const Json& data) { return data.at("slot") == slot && data.at("items").size() == 22; });
		REQUIRE(thirdOwn.has_value());
		const uint32_t thirdPopup = popupOf(*thirdOwn);
		run(client, "quickControl.clear", {{"track", track}});
		const Json hostChosen = run(client, "plugin.hostMenuChoose",
			{{"slot", slot}, {"popup", thirdPopup}, {"plugin", false},
				{"action", plugins::hostmenu::g_addQuickControl}});
		CHECK(hostChosen.at("chosen") == false);
		REQUIRE(until(
			[&]
			{
				const auto control = quickControl(client, track, 0);
				return control && control->at("target") == pluginTarget(slot, 3);
			}));
		const std::optional<Json> closedChosen = gnubase::test::waitForEvent(client, "plugin.hostMenuClosed",
			[slot, thirdPopup](const Json& data) { return data.at("slot") == slot && popupOf(data) == thirdPopup; });
		REQUIRE(closedChosen.has_value());
		CHECK(closedChosen->at("chosen") == false);
		CHECK(closedChosen->at("action") == 0);
		waitResult("p" + std::to_string(thirdPopup) + " c0 a0");

		// Choosing an entry of a popup that isn't open is refused.
		const Result none = client.call(
			"plugin.hostMenuChoose", {{"slot", slot}, {"popup", thirdPopup}, {"plugin", true}, {"action", 5}});
		CHECK(!none.ok());

		// Closing the editor closes its popup.
		const Json opened = run(client, "plugin.openEditor", {{"slot", slot}});
		const uint64_t openJob = opened.at("job").at("id").get<uint64_t>();
		REQUIRE(gnubase::test::waitForEvent(client, "plugin.editorOpened",
			[slot](const Json& data)
			{
				return data.at("slot") == slot;
			}).has_value());
		REQUIRE(gnubase::test::waitForJob(client, openJob).at("state") == "done");
		ask(8);
		const std::optional<Json> editorPopup = gnubase::test::waitForEvent(client, "plugin.hostMenu",
			[slot](const Json& data) { return data.at("slot") == slot && data.at("items").size() == 22; });
		REQUIRE(editorPopup.has_value());
		const uint32_t editorPopupId = popupOf(*editorPopup);
		const Json closeEditor = run(client, "plugin.closeEditor", {{"slot", slot}});
		const std::optional<Json> closedWithEditor =
			gnubase::test::waitForEvent(client, "plugin.hostMenuClosed", [slot, editorPopupId](const Json& data)
				{ return data.at("slot") == slot && popupOf(data) == editorPopupId; });
		REQUIRE(closedWithEditor.has_value());
		CHECK(closedWithEditor->at("chosen") == false);
		REQUIRE(
			gnubase::test::waitForJob(client, closeEditor.at("job").at("id").get<uint64_t>()).at("state") == "done");
	}

	// A popup whose plugin fails closes too.
	ask(8);
	const std::optional<Json> failing = gnubase::test::waitForEvent(client, "plugin.hostMenu",
		[slot](const Json& data) { return data.at("slot") == slot && data.at("items").size() == 22; });
	REQUIRE(failing.has_value());
	const uint32_t failingPopup = popupOf(*failing);
	const Json hosts = run(client, "pluginhost.get");
	uint32_t process = 0;
	for (const Json& host : hosts.at("hosts"))
		for (const Json& instance : host.at("instances"))
			if (instance.at("plugin") == "test:hostmenu")
				process = host.at("process").get<uint32_t>();
	REQUIRE(process != 0);
	REQUIRE(manager.kill(process));
	REQUIRE(until([&] { return !gnubase::platform::processExists(process); }));
	REQUIRE(gnubase::test::waitForEvent(client, "plugin.failed",
		[](const Json& data)
		{
			return data.at("plugin") == "test:hostmenu";
		}).has_value());
	const std::optional<Json> closedWithFailure = gnubase::test::waitForEvent(client, "plugin.hostMenuClosed",
		[slot, failingPopup](const Json& data) { return data.at("slot") == slot && popupOf(data) == failingPopup; });
	REQUIRE(closedWithFailure.has_value());
	CHECK(closedWithFailure->at("chosen") == false);
}
#endif
