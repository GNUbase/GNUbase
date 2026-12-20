// SPDX-License-Identifier: GPL-3.0-or-later
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/vst3/hostobjects.h"
#include "pluginhost/vst3/vst3format.h"
#include "vst3adapter/adaptertest.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// CMake passes the full path; the fallback only serves tools that compile this file on its own.
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif

using namespace gnubase;
using namespace gnubase::tests::vst3adapter;

namespace
{
	class TestListener final : public pluginhost::vst3::ComponentHandlerListener
	{
	public:
		bool editBegin(uint32_t /*id*/) override { return true; }
		bool editValue(uint32_t /*id*/, double /*normalized*/) override { return true; }
		bool editEnd(uint32_t /*id*/) override { return true; }
		bool restart(int32_t /*flags*/) override { return true; }
		void stateDirty() override {}
		void programListChanged() override {}
	};

	class TestHostMenu final : public plugin::HostContextMenu
	{
	public:
		bool populateHostContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override
		{
			populated = param;
			items.clear();
			if (failPopulate)
				return false;
			if (param != 7 && param != plugin::g_noParam)
				return false;
			items.push_back({plugin::MenuItem::Kind::Entry, 10, "Auto", true, true});
			items.push_back({plugin::MenuItem::Kind::Separator, 0, "", true, false});
			items.push_back({plugin::MenuItem::Kind::BeginSubmenu, 0, "More", true, false});
			items.push_back({plugin::MenuItem::Kind::Entry, 11, "Off", false, false});
			items.push_back({plugin::MenuItem::Kind::EndSubmenu, 0, "", true, false});
			items.push_back({plugin::MenuItem::Kind::Entry, 12, "Remote", true, false});
			if (!longLabel.empty())
				items.push_back({plugin::MenuItem::Kind::Entry, 13, longLabel, true, false});
			return true;
		}

		bool performHostContextMenuAction(uint32_t param, uint32_t action) override
		{
			performedParam = param;
			performedAction = action;
			++performed;
			return action != 11;
		}

		bool hostContextMenuCanPopup() const override { return canPopup; }

		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			++popups;
			popupParam = param;
			popupX = x;
			popupY = y;
			return popupResult;
		}

		uint32_t populated = 0xfffffffeu;
		bool failPopulate = false;
		std::string longLabel;
		bool canPopup = true;
		bool popupResult = true;
		uint32_t performedParam = 0xfffffffeu;
		uint32_t performedAction = 0;
		int performed = 0;
		int popups = 0;
		uint32_t popupParam = 0xfffffffeu;
		int32_t popupX = 0;
		int32_t popupY = 0;
	};

	class TestTarget final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Vst::IContextMenuTarget>>
	{
	public:
		vst::tresult PLUGIN_API executeMenuItem(vst::int32 tag) override
		{
			lastTag = tag;
			++calls;
			return tag == 9 ? vst::kResultOk : vst::kResultFalse;
		}

		int calls = 0;
		vst::int32 lastTag = 0;
	};

	vst::Vst::IContextMenuItem menuItem(const char* name, vst::int32 tag, vst::int32 flags)
	{
		vst::Vst::IContextMenuItem item{};
		for (size_t i = 0; name[i] != 0 && i < 127; ++i)
			item.name[i] = static_cast<vst::Vst::TChar>(static_cast<unsigned char>(name[i]));
		item.tag = tag;
		item.flags = flags;
		return item;
	}

	std::string nameOf(const vst::Vst::IContextMenuItem& item)
	{
		std::string text;
		for (size_t i = 0; i < 128 && item.name[i] != 0; ++i)
			text += static_cast<char>(item.name[i]);
		return text;
	}

	// The in-process host of the VST3 module: only the editor's parameter menu, for the adapter test plugin.
	class MenuHost final : public plugin::Host, public plugin::HostContextMenu
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return offerMenu ? plugin::provide<plugin::HostContextMenu>(this, id) : nullptr;
		}

		bool populateHostContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override
		{
			populated = param;
			items.clear();
			if (param != Gain)
				return false;
			items.push_back({plugin::MenuItem::Kind::Entry, 10, "Auto", true, true});
			items.push_back({plugin::MenuItem::Kind::Separator, 0, "", true, false});
			items.push_back({plugin::MenuItem::Kind::BeginSubmenu, 0, "More", true, false});
			items.push_back({plugin::MenuItem::Kind::Entry, 11, "Off", false, false});
			items.push_back({plugin::MenuItem::Kind::EndSubmenu, 0, "", true, false});
			items.push_back({plugin::MenuItem::Kind::Entry, 12, "Remote", true, false});
			return true;
		}

		bool performHostContextMenuAction(uint32_t param, uint32_t action) override
		{
			performedParam = param;
			performedAction = action;
			++performed;
			return action != 11;
		}

		bool hostContextMenuCanPopup() const override { return true; }

		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			++popups;
			popupParam = param;
			popupX = x;
			popupY = y;
			return true;
		}

		bool offerMenu = true;
		uint32_t populated = 0xfffffffeu;
		uint32_t performedParam = 0xfffffffeu;
		uint32_t performedAction = 0;
		int performed = 0;
		int popups = 0;
		uint32_t popupParam = 0xfffffffeu;
		int32_t popupX = 0;
		int32_t popupY = 0;
	};

	void triggerMenu(plugin::Plugin& plugin)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		plugin::EventList in(4);
		plugin::EventList out(16);
		plugin::Event event;
		event.offset = 0;
		event.type = plugin::EventType::ParamValue;
		event.param = Menu;
		event.value = 1.0;
		REQUIRE(in.push(event));
		params->flushParams(in, out);
	}

	std::string menuResult(plugin::Plugin& plugin)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		std::string text;
		REQUIRE(params->paramValueToText(MenuResult, 0.0, text));
		return text;
	}
}

TEST_CASE("a VST3 component handler offers the host's context menu through IComponentHandler3", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);

	vst::Vst::IComponentHandler3* handler3 = nullptr;
	REQUIRE(handler.queryInterface(vst::Vst::IComponentHandler3::iid, reinterpret_cast<void**>(&handler3)) ==
		vst::kResultOk);
	REQUIRE(handler3 != nullptr);

	const vst::Vst::ParamID param = 7;
	const vst::IPtr<vst::Vst::IContextMenu> menu =
		vst::IPtr<vst::Vst::IContextMenu>::adopt(handler3->createContextMenu(nullptr, &param));
	REQUIRE(menu.get() != nullptr);
	CHECK(hostMenu.populated == 7);
	REQUIRE(menu->getItemCount() == 6);

	struct Expected
	{
		const char* name;
		vst::int32 tag;
		vst::int32 flags;
		bool target;
	};
	const Expected expected[] = {{"Auto", 10, vst::Vst::IContextMenuItem::kIsChecked, true},
		{"", 0, vst::Vst::IContextMenuItem::kIsSeparator, false},
		{"More", 0, vst::Vst::IContextMenuItem::kIsGroupStart, false},
		{"Off", 11, vst::Vst::IContextMenuItem::kIsDisabled, true},
		{"", 0, vst::Vst::IContextMenuItem::kIsGroupEnd, false}, {"Remote", 12, 0, true}};
	for (vst::int32 i = 0; i < menu->getItemCount(); ++i)
	{
		vst::Vst::IContextMenuItem item{};
		vst::Vst::IContextMenuTarget* target = nullptr;
		REQUIRE(menu->getItem(i, item, &target) == vst::kResultOk);
		CHECK(nameOf(item) == expected[i].name);
		CHECK(item.tag == expected[i].tag);
		CHECK(item.flags == expected[i].flags);
		CHECK((target != nullptr) == expected[i].target);
		if (target != nullptr)
			target->release();
	}

	// A host entry runs the host's action for the parameter.
	vst::Vst::IContextMenuItem item{};
	vst::Vst::IContextMenuTarget* target = nullptr;
	REQUIRE(menu->getItem(0, item, &target) == vst::kResultOk);
	REQUIRE(target != nullptr);
	CHECK(target->executeMenuItem(item.tag) == vst::kResultOk);
	CHECK(hostMenu.performed == 1);
	CHECK(hostMenu.performedParam == 7);
	CHECK(hostMenu.performedAction == 10);
	CHECK(target->executeMenuItem(11) == vst::kResultFalse);
	CHECK(hostMenu.performed == 2);
	CHECK(hostMenu.performedAction == 11);

	// Off the main thread, the target refuses without reaching the host.
	vst::tresult threadResult = vst::kResultOk;
	std::thread worker([&] { threadResult = target->executeMenuItem(12); });
	worker.join();
	CHECK(threadResult == vst::kResultFalse);
	CHECK(hostMenu.performed == 2);
	target->release();

	// The popup asks the host to show its menu at the click.
	CHECK(menu->popup(12, 34) == vst::kResultOk);
	CHECK(hostMenu.popups == 1);
	CHECK(hostMenu.popupParam == 7);
	CHECK(hostMenu.popupX == 12);
	CHECK(hostMenu.popupY == 34);
	hostMenu.canPopup = false;
	CHECK(menu->popup(1, 2) == vst::kResultFalse);
	CHECK(hostMenu.popups == 1);
	hostMenu.canPopup = true;
	hostMenu.popupResult = false;
	CHECK(menu->popup(3, 4) == vst::kResultFalse);
	CHECK(hostMenu.popups == 2);
	hostMenu.popupResult = true;

	// A plugin adds, reads and removes its own entries with its own target.
	TestTarget pluginTarget;
	const vst::Vst::IContextMenuItem mine = menuItem("Mine", 9, 0);
	CHECK(menu->addItem(mine, &pluginTarget) == vst::kResultOk);
	REQUIRE(menu->getItemCount() == 7);
	vst::Vst::IContextMenuItem added{};
	vst::Vst::IContextMenuTarget* addedTarget = nullptr;
	REQUIRE(menu->getItem(6, added, &addedTarget) == vst::kResultOk);
	CHECK(nameOf(added) == "Mine");
	CHECK(added.tag == 9);
	CHECK(added.flags == 0);
	CHECK(addedTarget == &pluginTarget);
	CHECK(addedTarget->executeMenuItem(9) == vst::kResultOk);
	CHECK(pluginTarget.calls == 1);
	CHECK(pluginTarget.lastTag == 9);
	addedTarget->release();
	CHECK(menu->removeItem(mine, &pluginTarget) == vst::kResultOk);
	CHECK(menu->getItemCount() == 6);
	CHECK(menu->removeItem(mine, &pluginTarget) == vst::kResultFalse);
	vst::Vst::IContextMenuItem none{};
	CHECK(menu->getItem(6, none, nullptr) == vst::kInvalidArgument);

	// A generic menu has the host's entries for the whole plugin.
	const vst::IPtr<vst::Vst::IContextMenu> generic =
		vst::IPtr<vst::Vst::IContextMenu>::adopt(handler3->createContextMenu(nullptr, nullptr));
	REQUIRE(generic.get() != nullptr);
	CHECK(hostMenu.populated == plugin::g_noParam);
	CHECK(generic->getItemCount() == 6);

	// Failures give no menu.
	hostMenu.failPopulate = true;
	CHECK(handler3->createContextMenu(nullptr, &param) == nullptr);
	hostMenu.failPopulate = false;
	pluginhost::vst3::ComponentHandler bare(listener);
	CHECK(
		bare.queryInterface(vst::Vst::IComponentHandler3::iid, reinterpret_cast<void**>(&handler3)) == vst::kResultOk);
	CHECK(handler3->createContextMenu(nullptr, &param) == nullptr);

	// Off the main thread, no menu is made.
	pluginhost::vst3::ComponentHandler own(listener);
	own.setHostContextMenu(&hostMenu);
	REQUIRE(
		own.queryInterface(vst::Vst::IComponentHandler3::iid, reinterpret_cast<void**>(&handler3)) == vst::kResultOk);
	vst::Vst::IContextMenu* threaded = nullptr;
	hostMenu.populated = 0xfffffffeu;
	std::thread menuThread([&] { threaded = handler3->createContextMenu(nullptr, &param); });
	menuThread.join();
	CHECK(threaded == nullptr);
	CHECK(hostMenu.populated == 0xfffffffeu);

	// Popup refuses off the main thread too.
	std::thread popupThread([&] { threadResult = menu->popup(5, 6); });
	popupThread.join();
	CHECK(threadResult == vst::kResultFalse);
	CHECK(hostMenu.popups == 2);
}

TEST_CASE("a VST3 context menu cuts a long host label at a character boundary", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);

	vst::Vst::IComponentHandler3* handler3 = nullptr;
	REQUIRE(handler.queryInterface(vst::Vst::IComponentHandler3::iid, reinterpret_cast<void**>(&handler3)) ==
		vst::kResultOk);
	const vst::Vst::ParamID param = 7;

	const auto lastLabel = [&](const std::string& label)
	{
		hostMenu.longLabel = label;
		const vst::IPtr<vst::Vst::IContextMenu> menu =
			vst::IPtr<vst::Vst::IContextMenu>::adopt(handler3->createContextMenu(nullptr, &param));
		REQUIRE(menu.get() != nullptr);
		REQUIRE(menu->getItemCount() == 7);
		vst::Vst::IContextMenuItem item{};
		REQUIRE(menu->getItem(6, item, nullptr) == vst::kResultOk);
		std::basic_string<vst::Vst::TChar> units;
		for (size_t i = 0; i < 128 && item.name[i] != 0; ++i)
			units += item.name[i];
		return units;
	};

	// "u umlaut" then 149 letters: 127 bytes fit, the umlaut stays one character.
	const std::string umlaut = "\xc3\xbc";
	const auto first = lastLabel(umlaut + std::string(149, 'a'));
	REQUIRE(first.size() == 126);
	CHECK(first[0] == 0x00fc);
	CHECK(first[1] == 'a');
	CHECK(first[125] == 'a');

	// The cut would fall inside the umlaut: it moves back before it instead of writing half of it.
	const auto second = lastLabel(std::string(126, 'a') + umlaut + "bc");
	REQUIRE(second.size() == 126);
	CHECK(second[125] == 'a');

	// Invalid UTF-8 gives '?' for the bytes from 0x80.
	const auto invalid = lastLabel("a\xffz");
	REQUIRE(invalid.size() == 3);
	CHECK(invalid[0] == 'a');
	CHECK(invalid[1] == '?');
	CHECK(invalid[2] == 'z');
}

TEST_CASE("a VST3 context menu refuses popup while it holds plugin items", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);

	vst::Vst::IComponentHandler3* handler3 = nullptr;
	REQUIRE(handler.queryInterface(vst::Vst::IComponentHandler3::iid, reinterpret_cast<void**>(&handler3)) ==
		vst::kResultOk);
	REQUIRE(handler3 != nullptr);

	const vst::Vst::ParamID param = 7;
	const vst::IPtr<vst::Vst::IContextMenu> menu =
		vst::IPtr<vst::Vst::IContextMenu>::adopt(handler3->createContextMenu(nullptr, &param));
	REQUIRE(menu.get() != nullptr);

	CHECK(menu->popup(12, 34) == vst::kResultOk);
	CHECK(hostMenu.popups == 1);

	// With a plugin item the host cannot show the plugin's target, so the plugin builds its own menu from getItem.
	TestTarget pluginTarget;
	const vst::Vst::IContextMenuItem mine = menuItem("Mine", 9, 0);
	REQUIRE(menu->addItem(mine, &pluginTarget) == vst::kResultOk);
	CHECK(menu->popup(12, 34) == vst::kResultFalse);
	CHECK(hostMenu.popups == 1);

	// Once the plugin removes its items, the host's menu pops up again.
	REQUIRE(menu->removeItem(mine, &pluginTarget) == vst::kResultOk);
	CHECK(menu->popup(12, 34) == vst::kResultOk);
	CHECK(hostMenu.popups == 2);
}

TEST_CASE(
	"a VST3 plugin's context menu request reaches the host's HostContextMenu through the adapter", "[integration]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeVst3Format();
	const std::unique_ptr<plugin::Factory> factory = format->load(GNUBASE_VST3_ADAPTERTEST);
	REQUIRE(factory->count() > 0);

	MenuHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());

	triggerMenu(*plugin);
	CHECK(menuResult(*plugin) == "Auto:10:ct;:0:s;More:0:g;Off:11:dt;:0:h;Remote:12:et;exec=1;popup=1");
	CHECK(host.populated == Gain);
	CHECK(host.performed == 1);
	CHECK(host.performedParam == Gain);
	CHECK(host.performedAction == 10);
	CHECK(host.popups == 1);
	CHECK(host.popupParam == Gain);
	CHECK(host.popupX == 12);
	CHECK(host.popupY == 34);

	// Without the host extension, the plugin gets no menu.
	host.offerMenu = false;
	const std::unique_ptr<plugin::Plugin> bare = factory->create(factory->descriptor(0).id, host);
	REQUIRE(bare != nullptr);
	REQUIRE(bare->init());
	triggerMenu(*bare);
	CHECK(menuResult(*bare) == "no menu");
}
