// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/hostmanager.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/vst3/hostobjects.h"
#include "pluginhost/vst3/vst3format.h"
#include "testutils/testutils.h"
#include "vst3adapter/adaptertest.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

// CMake passes the full path; the fallback only serves tools that compile this file on its own.
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif

using namespace gnubase;
using namespace gnubase::tests::vst3adapter;
using namespace std::chrono_literals;

namespace
{
	// What the adapter test plugin sees of GNUbase's menu (MenuHost), after it ran the first entry and popped it up.
	constexpr const char* g_hostMenuResult = "Auto:10:ct;:0:s;More:0:g;Off:11:dt;:0:h;Remote:12:et;exec=1;popup=1";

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
			for (const std::string& label : longLabels)
			{
				items.push_back({plugin::MenuItem::Kind::Entry, 1, label, true, false});
				items.push_back({plugin::MenuItem::Kind::BeginSubmenu, 0, label, true, false});
				items.push_back({plugin::MenuItem::Kind::EndSubmenu, 0, "", true, false});
			}
			if (!longLabels.empty())
				return true;
			if (param != 7 && param != plugin::g_noParam)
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

		bool hostContextMenuCanPopup() const override { return canPopup; }

		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			++popups;
			popupParam = param;
			popupX = x;
			popupY = y;
			return popupResult;
		}

		std::vector<std::string> longLabels; // the menu's only entries and submenus, if there are any
		uint32_t populated = 0xfffffffeu;
		bool failPopulate = false;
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

	// A host that shows plugins' entries: keeps what it was asked to show.
	class TestPopup final : public plugin::HostMenuPopup
	{
	public:
		uint32_t popUpHostMenu(
			uint32_t param, const std::vector<plugin::MenuItem>& menu, int32_t /*x*/, int32_t /*y*/) override
		{
			lastParam = param;
			items = menu;
			return refuse ? 0 : ++popups;
		}

		std::vector<plugin::MenuItem> items;
		uint32_t lastParam = 0;
		uint32_t popups = 0;
		bool refuse = false;
	};

	// A target as plugins have them, which deletes itself on its last release. Counts itself in `alive`, and its calls'
	// tags in `calls`.
	class CountedTarget final : public vst::U::Implements<vst::U::Directly<vst::Vst::IContextMenuTarget>>
	{
	public:
		CountedTarget(int& alive, std::vector<vst::int32>& calls) : m_alive(alive), m_calls(calls) { ++m_alive; }
		~CountedTarget() override { --m_alive; }
		CountedTarget(const CountedTarget&) = delete;
		CountedTarget& operator=(const CountedTarget&) = delete;

		vst::tresult PLUGIN_API executeMenuItem(vst::int32 tag) override
		{
			m_calls.push_back(tag);
			return vst::kResultOk;
		}

	private:
		int& m_alive;
		std::vector<vst::int32>& m_calls;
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

	// The in-process host of the VST3 module: only the editor's parameter menu, for the adapter test plugin, and with
	// `offerPopup` also the popup with a plugin's own entries.
	class MenuHost final : public plugin::Host, public plugin::HostContextMenu, public plugin::HostMenuPopup
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			if (offerPopup && id == plugin::HostMenuPopup::extensionId())
				return static_cast<plugin::HostMenuPopup*>(this);
			return offerMenu ? plugin::provide<plugin::HostContextMenu>(this, id) : nullptr;
		}

		uint32_t popUpHostMenu(
			uint32_t param, const std::vector<plugin::MenuItem>& items, int32_t x, int32_t y) override
		{
			ownItems = items;
			popupParam = param;
			popupX = x;
			popupY = y;
			return ++ownPopups;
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
		bool offerPopup = false;
		std::vector<plugin::MenuItem> ownItems;
		uint32_t ownPopups = 0;
		uint32_t populated = 0xfffffffeu;
		uint32_t performedParam = 0xfffffffeu;
		uint32_t performedAction = 0;
		int performed = 0;
		int popups = 0;
		uint32_t popupParam = 0xfffffffeu;
		int32_t popupX = 0;
		int32_t popupY = 0;
	};

	// The engine's side of a hosted plugin's menus, called on the host manager's job thread. The next popup's id is
	// `popup`; while `held` is set, reading GNUbase's entries doesn't return.
	class EngineMenus final : public plugin::Host, public plugin::HostContextMenu, public plugin::HostMenuPopup
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostContextMenu, plugin::HostMenuPopup>(this, id);
		}

		bool populateHostContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override
		{
			++populated;
			waiting = true;
			while (held)
				std::this_thread::sleep_for(1ms);
			waiting = false;
			return m_menu.populateHostContextMenu(param, items);
		}
		bool performHostContextMenuAction(uint32_t param, uint32_t action) override
		{
			performed = param == Gain ? action : 0;
			return true;
		}
		bool hostContextMenuCanPopup() const override { return true; }
		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			return param == Gain && x == 12 && y == 34;
		}
		uint32_t popUpHostMenu(
			uint32_t param, const std::vector<plugin::MenuItem>& items, int32_t x, int32_t y) override
		{
			const bool expected = items.size() == 1 && items[0].kind == plugin::MenuItem::Kind::Entry &&
				items[0].label == "Mine" && items[0].enabled;
			if (param != Gain || x != 56 || y != 78 || !expected)
				return 0;
			mine = items[0].action;
			return ++popup;
		}

		std::atomic<bool> held{false};
		std::atomic<bool> waiting{false};
		std::atomic<int> populated{0};
		std::atomic<uint32_t> performed{0};
		std::atomic<uint32_t> popup{0};
		std::atomic<uint32_t> mine{0}; // the action of the plugin's entry

	private:
		MenuHost m_menu;
	};

	// Lets the engine's side go when a test ends early.
	class Release
	{
	public:
		explicit Release(EngineMenus& menus) : m_menus(menus) {}
		~Release() { m_menus.held = false; }
		Release(const Release&) = delete;
		Release& operator=(const Release&) = delete;

	private:
		EngineMenus& m_menus;
	};

	template <typename Condition> bool eventually(Condition condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(5ms);
		}
		return true;
	}

	// Makes an instance's plugin ask for its menu `times` times in one request, without a proxy.
	bool requestMenus(plugin::remote::HostConnection& host, uint32_t instance, int times)
	{
		plugin::EventList events(4);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = Menu;
		event.value = 1.0;
		for (int i = 0; i < times; ++i)
			REQUIRE(events.push(event));
		plugin::remote::Writer writer;
		write(writer, events);
		return host.request(plugin::remote::Message::FlushParams, instance, writer.data(), 30s).ok;
	}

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

TEST_CASE("a VST3 context menu cuts the host's long labels after a whole character", "[unit]")
{
	struct Case
	{
		std::string label; // UTF-8
		std::u16string expected;
	};
	const auto x = [](size_t count) { return std::string(count, 'x'); };
	const auto x16 = [](size_t count) { return std::u16string(count, u'x'); };
	const std::string face = "\xf0\x9f\x98\x80"; // two UTF-16 units
	const std::u16string face16 = u"\U0001f600";
	const Case cases[] = {
		{"\xc3\xbc\xe2\x82\xac" + face, u"\u00fc\u20ac" + face16},          // 2, 3 and 4 bytes
		{x(127), x16(127)},                                                 // just fits
		{x(100) + "\xc3\xbc" + x(100), x16(100) + u"\u00fc" + x16(26)},     // cut behind the character
		{x(126) + "\xc3\xbc" + x(10), x16(126) + u"\u00fc"},                // the character is the last one
		{x(125) + face, x16(125) + face16},                                 // a pair that just fits
		{x(126) + face + x(10), x16(126)},                                  // the cut would split the pair
		{"a\xff\xc3z\xe2\x82", u"a??z??"},                                  // invalid and incomplete bytes
		{"\xc0\x80\xed\xa0\x80", u"?????"},                                 // overlong, and a surrogate
		{"\xff" + x(125) + "\xc3\xbc" + face, u"?" + x16(125) + u"\u00fc"}, // both, in a long label
		{x(126) + "\xff\xff", x16(126) + u"?"},
		{"", u""},
	};

	TestListener listener;
	TestHostMenu hostMenu;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);
	for (const Case& test : cases)
		hostMenu.longLabels.push_back(test.label);
	const vst::Vst::ParamID param = 7;
	const auto menu = vst::IPtr<vst::Vst::IContextMenu>::adopt(handler.createContextMenu(nullptr, &param));
	REQUIRE(menu.get() != nullptr);
	// Each label is an entry's and a submenu's.
	REQUIRE(menu->getItemCount() == static_cast<vst::int32>(3 * std::size(cases)));
	for (size_t i = 0; i < 3 * std::size(cases); ++i)
	{
		CAPTURE(i);
		vst::Vst::IContextMenuItem item{};
		REQUIRE(menu->getItem(static_cast<vst::int32>(i), item, nullptr) == vst::kResultOk);
		std::u16string text;
		for (size_t unit = 0; unit < std::size(item.name) && item.name[unit] != 0; ++unit)
			text += static_cast<char16_t>(item.name[unit]);
		CHECK((text == (i % 3 == 2 ? std::u16string() : cases[i / 3].expected)));
	}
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

TEST_CASE("a VST3 context menu's popup shows the plugin's own items and calls the chosen one's target", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	TestPopup popup;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);
	handler.setHostMenuPopup(&popup);

	int alive = 0;
	std::vector<vst::int32> calls;
	const vst::Vst::ParamID param = 7;
	const auto createMenu = [&]
	{ return vst::IPtr<vst::Vst::IContextMenu>::adopt(handler.createContextMenu(nullptr, &param)); };
	// Adds an item with a target of its own to which only the menu keeps a reference.
	const auto add = [&](vst::Vst::IContextMenu& menu, const vst::Vst::IContextMenuItem& item)
	{
		auto target = std::make_unique<CountedTarget>(alive, calls);
		const auto owned = vst::IPtr<vst::Vst::IContextMenuTarget>::adopt(target.release());
		REQUIRE(menu.addItem(item, owned) == vst::kResultOk);
	};
	using Item = vst::Vst::IContextMenuItem;
	using Kind = plugin::MenuItem::Kind;

	{
		const auto menu = createMenu();
		REQUIRE(menu.get() != nullptr);
		REQUIRE(menu->addItem(menuItem("", 0, Item::kIsGroupEnd), nullptr) == vst::kResultOk); // ends nothing: left out
		add(*menu, menuItem("Zoom", 70, Item::kIsChecked));
		REQUIRE(menu->addItem(menuItem("", 0, Item::kIsSeparator), nullptr) == vst::kResultOk);
		REQUIRE(menu->addItem(menuItem("Sizes", 0, Item::kIsGroupStart), nullptr) == vst::kResultOk);
		add(*menu, menuItem("Big", 70, 0)); // the same tag with another target
		add(*menu, menuItem("Huge", 71, Item::kIsDisabled));
		Item odd = menuItem("No target", 72, 0);
		odd.name[2] = static_cast<vst::Vst::TChar>(0xd800); // an unpaired surrogate
		REQUIRE(menu->addItem(odd, nullptr) == vst::kResultOk);
		REQUIRE(menu->popup(12, 34) == vst::kResultOk);
	}
	CHECK(hostMenu.popups == 0);
	CHECK(popup.lastParam == 7);
	// The group that the plugin left open is closed.
	const plugin::MenuItem expected[] = {{Kind::Entry, 0, "Zoom", true, true}, {Kind::Separator, 0, "", true, false},
		{Kind::BeginSubmenu, 0, "Sizes", true, false}, {Kind::Entry, 1, "Big", true, false},
		{Kind::Entry, 2, "Huge", false, false}, {Kind::Entry, 3, "No?target", false, false},
		{Kind::EndSubmenu, 0, "", true, false}};
	REQUIRE(popup.items.size() == std::size(expected));
	for (size_t i = 0; i < std::size(expected); ++i)
	{
		CAPTURE(i);
		CHECK(popup.items[i].kind == expected[i].kind);
		CHECK(popup.items[i].action == expected[i].action);
		CHECK(popup.items[i].label == expected[i].label);
		CHECK(popup.items[i].enabled == expected[i].enabled);
		CHECK(popup.items[i].checked == expected[i].checked);
	}

	// The plugin let go of the menu and the targets, as when its editor closes: they live until the popup closes.
	CHECK(alive == 3);
	handler.menuClosed(popup.popups + 1, true, 1); // another popup's id
	CHECK(alive == 3);
	handler.menuClosed(popup.popups, true, 1);
	CHECK(calls == std::vector<vst::int32>{70});
	CHECK(alive == 0);
	handler.menuClosed(popup.popups, true, 1); // closed already
	CHECK(calls.size() == 1);

	// Closed without a choice, or with one there is no entry for.
	for (const bool chosen : {false, true})
	{
		const auto menu = createMenu();
		add(*menu, menuItem("Mine", 9, 0));
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
		handler.menuClosed(popup.popups, chosen, chosen ? 1 : 0);
		CHECK(calls.size() == 1);
	}
	CHECK(alive == 0);

	// A refused popup leaves the open one alone, a new one replaces it, and terminating the plugin drops it.
	{
		const auto menu = createMenu();
		add(*menu, menuItem("First", 1, 0));
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
	}
	{
		const auto menu = createMenu();
		add(*menu, menuItem("Second", 2, 0));
		popup.refuse = true;
		CHECK(menu->popup(1, 2) == vst::kResultFalse);
		CHECK(alive == 2);
		popup.refuse = false;
		CHECK(menu->popup(1, 2) == vst::kResultOk);
		CHECK(alive == 1);
	}
	CHECK(alive == 1);
	handler.dropMenu();
	CHECK(alive == 0);
	handler.menuClosed(popup.popups, true, 0);
	CHECK(calls.size() == 1);
}

TEST_CASE("a VST3 context menu's popup gets clean labels, kinds and a limited number of items", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	TestPopup popup;
	TestTarget target; // outlives the handler, which holds it while the popup is open
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);
	handler.setHostMenuPopup(&popup);
	const vst::Vst::ParamID param = 7;
	const auto menu = vst::IPtr<vst::Vst::IContextMenu>::adopt(handler.createContextMenu(nullptr, &param));
	REQUIRE(menu.get() != nullptr);
	const auto add = [&](const vst::Vst::IContextMenuItem& item)
	{ REQUIRE(menu->addItem(item, &target) == vst::kResultOk); };
	// An item whose label holds these UTF-16 units from `at` on, after as many x.
	const auto label = [](size_t at, std::initializer_list<int> units)
	{
		vst::Vst::IContextMenuItem item{};
		std::fill_n(item.name, at, static_cast<vst::Vst::TChar>('x'));
		for (const int unit : units)
			item.name[at++] = static_cast<vst::Vst::TChar>(unit);
		return item;
	};

	SECTION("invalid UTF-16")
	{
		add(label(1, {0xd83d}));                       // a high surrogate at the end
		add(label(1, {0xde00, 'b'}));                  // a low one alone
		add(label(1, {0xd83d, 0xd83d, 0xde00}));       // a high one before a pair
		add(label(126, {0xd83d, 0xde00}));             // a pair that no terminator follows
		add(label(125, {0xd83d, 0xde00, 'b'}));        // one that just fits
		add(label(0, {0xe4, 0x20ac, 0xd83d, 0xde00})); // 2, 3 and 4 bytes
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
		const std::string expected[] = {"x", "x?b", "x?\xf0\x9f\x98\x80", std::string(126, 'x'),
			std::string(125, 'x') + "\xf0\x9f\x98\x80", "\xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80"};
		REQUIRE(popup.items.size() == std::size(expected));
		for (size_t i = 0; i < std::size(expected); ++i)
		{
			CAPTURE(i);
			CHECK(popup.items[i].label == expected[i]);
		}
	}

	SECTION("a group's start and end by their own flags alone")
	{
		using Item = vst::Vst::IContextMenuItem;
		add(menuItem("Group", 0, Item::kIsGroupStart & ~Item::kIsDisabled));
		add(menuItem("Entry", 1, 0));
		add(menuItem("", 0, Item::kIsGroupEnd & ~Item::kIsSeparator));
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
		REQUIRE(popup.items.size() == 3);
		CHECK(popup.items[0].kind == plugin::MenuItem::Kind::BeginSubmenu);
		CHECK(popup.items[0].label == "Group");
		CHECK(popup.items[1].kind == plugin::MenuItem::Kind::Entry);
		CHECK(popup.items[2].kind == plugin::MenuItem::Kind::EndSubmenu);
	}

	SECTION("too many items")
	{
		add(menuItem("Group", 0, vst::Vst::IContextMenuItem::kIsGroupStart));
		for (int i = 0; i < 1100; ++i)
			add(menuItem("Entry", i, 0));
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
		REQUIRE(popup.items.size() == 1024);
		CHECK(popup.items[1022].action == 1021);
		CHECK(popup.items[1023].kind == plugin::MenuItem::Kind::EndSubmenu);
	}
}

TEST_CASE("a VST3 context menu's popup without plugin items replaces the open one with some", "[unit]")
{
	TestListener listener;
	TestHostMenu hostMenu;
	TestPopup popup;
	pluginhost::vst3::ComponentHandler handler(listener);
	handler.setHostContextMenu(&hostMenu);
	handler.setHostMenuPopup(&popup);
	int alive = 0;
	std::vector<vst::int32> calls;
	const vst::Vst::ParamID param = 7;
	{
		const auto menu = vst::IPtr<vst::Vst::IContextMenu>::adopt(handler.createContextMenu(nullptr, &param));
		auto target = std::make_unique<CountedTarget>(alive, calls);
		const auto owned = vst::IPtr<vst::Vst::IContextMenuTarget>::adopt(target.release());
		REQUIRE(menu->addItem(menuItem("Mine", 9, 0), owned) == vst::kResultOk);
		REQUIRE(menu->popup(1, 2) == vst::kResultOk);
	}
	const auto plain = vst::IPtr<vst::Vst::IContextMenu>::adopt(handler.createContextMenu(nullptr, &param));
	hostMenu.popupResult = false;
	CHECK(plain->popup(1, 2) == vst::kResultFalse);
	CHECK(alive == 1); // refused: the open one stays
	hostMenu.popupResult = true;
	CHECK(plain->popup(1, 2) == vst::kResultOk);
	CHECK(alive == 0);
	handler.menuClosed(popup.popups, true, 0);
	CHECK(calls.empty());
}

TEST_CASE("a VST3 plugin's own menu entry goes through the adapter to the host's popup and back", "[integration]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeVst3Format();
	const std::unique_ptr<plugin::Factory> factory = format->load(GNUBASE_VST3_ADAPTERTEST);
	REQUIRE(factory->count() > 0);
	MenuHost host;
	host.offerPopup = true;
	std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* menu = plugin::extension<plugin::MenuPopup>(*plugin);
	REQUIRE(menu != nullptr);

	triggerMenu(*plugin);
	const std::string shown = std::string(g_hostMenuResult) + ";own=1";
	CHECK(menuResult(*plugin) == shown);
	CHECK(host.popups == 1); // the first one, without the plugin's entry
	REQUIRE(host.ownPopups == 1);
	CHECK(host.popupParam == Gain);
	CHECK(host.popupX == 56);
	CHECK(host.popupY == 78);
	REQUIRE(host.ownItems.size() == 1);
	CHECK(host.ownItems[0].label == "Mine");
	CHECK(host.ownItems[0].enabled);
	menu->hostMenuClosed(host.ownPopups + 1, true, host.ownItems[0].action); // another popup's id
	CHECK(menuResult(*plugin) == shown);
	menu->hostMenuClosed(host.ownPopups, true, host.ownItems[0].action);
	CHECK(menuResult(*plugin) == shown + ";mine=9");

	// The plugin goes while its popup is open: the adapter lets go of the target before the controller terminates,
	// which the next instance reports.
	triggerMenu(*plugin);
	REQUIRE(host.ownPopups == 2);
	plugin = nullptr;
	const std::unique_ptr<plugin::Plugin> next = factory->create(factory->descriptor(0).id, host);
	REQUIRE(next != nullptr);
	REQUIRE(next->init());
	CHECK(menuResult(*next) == "none");
}

TEST_CASE("a hosted VST3 plugin's menu requests reach the engine in every hosting mode", "[integration]")
{
	EngineMenus engine;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.query = 30s; // so a loaded machine doesn't make the test's own calls late
	engine::plugins::HostManager manager(options);
	const std::string id = pluginhost::makeVst3Format()->load(GNUBASE_VST3_ADAPTERTEST)->descriptor(0).id;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({id, GNUBASE_VST3_ADAPTERTEST, "GNUbase"}, &engine).get();
	REQUIRE(remote);
	const Release release(engine);
	const std::string shown = std::string(g_hostMenuResult) + ";own=1";

	// The engine's answers come from a job, so one can be late on a loaded machine: then the plugin asks again.
	const auto open = [&]
	{
		return eventually(
			[&]
			{
				triggerMenu(*remote);
				return menuResult(*remote) == shown;
			});
	};
	for (const auto mode : {engine::plugins::HostingMode::Shared, engine::plugins::HostingMode::PerVendor,
			 engine::plugins::HostingMode::PerPlugin, engine::plugins::HostingMode::PerInstance})
	{
		INFO(engine::plugins::toString(mode));
		REQUIRE(manager.setMode(mode).get().empty());
		auto* menu = plugin::extension<plugin::MenuPopup>(*remote);
		REQUIRE(menu != nullptr);
		engine.performed = 0;
		REQUIRE(open());
		CHECK(engine.performed == 10);

		// The choice reaches the plugin's target: once, and only for the open popup.
		menu->hostMenuClosed(engine.popup + 1, true, engine.mine);
		CHECK(menuResult(*remote) == shown);
		menu->hostMenuClosed(engine.popup, true, engine.mine);
		CHECK(menuResult(*remote) == shown + ";mine=9");
		menu->hostMenuClosed(engine.popup, true, engine.mine);
		CHECK(menuResult(*remote) == shown + ";mine=9");

		// Neither closing without a choice nor an action the plugin didn't offer calls it.
		for (const bool chosen : {false, true})
		{
			REQUIRE(open());
			menu->hostMenuClosed(engine.popup, chosen, engine.mine + 1);
			CHECK(menuResult(*remote) == shown);
		}
	}

	// A popup of the instance before a move means nothing to the new one.
	REQUIRE(open());
	const uint32_t before = engine.popup;
	REQUIRE(manager.setMode(engine::plugins::HostingMode::Shared).get().empty());
	auto* menu = plugin::extension<plugin::MenuPopup>(*remote);
	REQUIRE(menu != nullptr);
	const std::string moved = menuResult(*remote); // the trigger's value may have moved along and asked for a menu
	menu->hostMenuClosed(before, true, engine.mine);
	CHECK(menuResult(*remote) == moved);

	// An engine that doesn't answer: the plugin goes on without the menu, and the late answer goes to no later
	// question.
	engine.held = true;
	REQUIRE(eventually(
		[&]
		{
			triggerMenu(*remote);
			return engine.waiting.load(); // not yet if the job came so late that the question was left out
		}));
	CHECK(menuResult(*remote) == "no menu");
	engine.held = false;
	REQUIRE(open());

	// The host process dies while the menu is open: closing it does nothing, and doesn't wait.
	remote->host()->kill();
	REQUIRE(remote->host()->exited());
	menu->hostMenuClosed(engine.popup, true, engine.mine);
	triggerMenu(*remote);
}

TEST_CASE("a hosted plugin's menu request that is too late, or whose host process died, opens nothing", "[integration]")
{
	EngineMenus engine;
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	plugin::remote::Deadlines deadlines;
	deadlines.query = 30s; // as above
	const std::string id = pluginhost::makeVst3Format()->load(GNUBASE_VST3_ADAPTERTEST)->descriptor(0).id;
	plugin::remote::RemotePlugin remote(id, GNUBASE_VST3_ADAPTERTEST, host, deadlines, &engine);
	REQUIRE(remote.init());
	std::atomic<bool> asked{false};
	remote.onNotification([&] { asked = true; });

	// The plugin fails and is reloaded in another host process while its question waits in the old one.
	const std::shared_ptr<plugin::remote::HostConnection> other = plugin::remote::HostConnection::launch(options);
	std::thread trigger([&] { static_cast<void>(requestMenus(*host, 1, 1)); }); // the host's first instance
	bool arrived = eventually([&] { return asked.load(); });
	remote.fail(plugin::remote::Failure::Deadline);
	std::string error;
	const bool reloaded = remote.reload(other, error);
	remote.recover();
	remote.refresh();
	trigger.join();
	CHECK(arrived);
	CHECK(reloaded);
	CHECK(engine.populated == 0);

	// Nobody answers until the plugin has given up, which the reply to its request shows.
	asked = false;
	triggerMenu(remote);
	CHECK(asked);
	remote.refresh();
	CHECK(engine.populated == 0);
	CHECK(menuResult(remote) == "no menu");

	// The host process dies while its question waits. The plugin asks until a question gets through: the one before has
	// used up the time to wait, which the host's main loop gives back only once it has found no other waiting.
	asked = false;
	trigger = std::thread(
		[&]
		{
			static_cast<void>(eventually(
				[&]
				{
					triggerMenu(remote);
					return asked.load();
				}));
		});
	arrived = eventually([&] { return asked.load(); });
	other->kill();
	const bool exited = other->exited();
	remote.refresh();
	trigger.join();
	CHECK(arrived);
	CHECK(exited);
	CHECK(engine.populated == 0);
}

TEST_CASE("a plugin's questions in one request share the time to wait for the engine", "[integration]")
{
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	const uint32_t instance = host->newInstance();
	std::atomic<int> questions{0};
	std::atomic<uint32_t> last{0};
	host->listen(
		instance,
		[](plugin::remote::Notification /*notification*/, uint32_t /*detail*/, uint32_t /*extra*/,
			const std::vector<uint8_t>& /*payload*/) {},
		[&](plugin::remote::Message /*type*/, uint32_t question, const std::vector<uint8_t>& /*body*/)
		{
			last = question;
			++questions;
		});
	plugin::remote::Writer create;
	create.string(pluginhost::makeVst3Format()->load(GNUBASE_VST3_ADAPTERTEST)->descriptor(0).id);
	create.string(GNUBASE_VST3_ADAPTERTEST);
	create.u8(0); // no track info
	create.u8(plugin::remote::OffersContextMenu);
	REQUIRE(host->request(plugin::remote::Message::Create, instance, create.data(), 30s).ok);

	// Nobody answers the first question, so the second fails without reaching the engine.
	REQUIRE(requestMenus(*host, instance, 2));
	CHECK(questions == 1);
	CHECK(!host->waitsFor(last)); // the reply shows that the plugin has given up
	// Requests have the whole time again once the host's main loop has found no other waiting. The next one can still
	// come before that, so the plugin asks until a question gets through.
	REQUIRE(eventually(
		[&]
		{
			REQUIRE(requestMenus(*host, instance, 1));
			return questions == 2;
		}));
	host->listen(instance, {});
}

TEST_CASE("closing a VST3 editor drops the open popup's targets before the view goes", "[integration]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeVst3Format();
	const std::unique_ptr<plugin::Factory> factory = format->load(GNUBASE_VST3_ADAPTERTEST);
	REQUIRE(factory->count() > 0);
	MenuHost host;
	host.offerPopup = true;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* menu = plugin::extension<plugin::MenuPopup>(*plugin);
	auto* gui = plugin::extension<plugin::Gui>(*plugin);
	REQUIRE(menu != nullptr);
	REQUIRE(gui != nullptr);
	// The test plugin's view opens no window, so any handle does.
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiSetParent({plugin::WindowApi::Win32, 1234, {}}));

	// While the editor is open, the choice reaches the plugin's target.
	const std::string shown = std::string(g_hostMenuResult) + ";own=1";
	triggerMenu(*plugin);
	REQUIRE(host.ownPopups == 1);
	menu->hostMenuClosed(1, true, 0);
	CHECK(menuResult(*plugin) == shown + ";mine=9");

	std::string log;
	SECTION("the editor closes")
	{
		triggerMenu(*plugin);
		REQUIRE(host.ownPopups == 2);
		gui->guiDestroy();
		REQUIRE(plugin::extension<plugin::Params>(*plugin)->paramValueToText(ViewLog, 0.0, log));
		CHECK(log.find("removed;no frame;gone;") != std::string::npos);
	}
	SECTION("the view moves to another window")
	{
		triggerMenu(*plugin);
		REQUIRE(host.ownPopups == 2);
		REQUIRE(gui->guiSetParent({plugin::WindowApi::Win32, 5678, {}}));
		REQUIRE(plugin::extension<plugin::Params>(*plugin)->paramValueToText(ViewLog, 0.0, log));
		CHECK(log.find("removed;attach=HWND:5678;") != std::string::npos);
	}
	CHECK(log.find("removed with menu targets") == std::string::npos);

	// The choice the user makes after that reaches no target.
	menu->hostMenuClosed(2, true, 0);
	CHECK(menuResult(*plugin) == shown);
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
	CHECK(menuResult(*plugin) == std::string(g_hostMenuResult) + ";own=0"); // this host shows no entries of plugins
	CHECK(plugin::extension<plugin::MenuPopup>(*plugin) == nullptr);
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
