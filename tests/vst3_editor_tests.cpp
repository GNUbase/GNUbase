// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/hostmanager.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/vst3/editor.h"
#include "pluginhost/vst3/vst3format.h"
#include "vst3adapter/adaptertest.h"

#ifdef _WIN32
#include "platform/winutf8.h"
#include <windows.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-pluginhost"
#endif

using namespace gnubase;
using namespace gnubase::tests::vst3adapter;

namespace
{
	// The test plugin's view opens no window, so any handle does, of any window kind but Wayland's.
	const plugin::WindowHandle g_parent{plugin::WindowApi::Win32, 1234, {}};

	class EditorHost final : public plugin::Host,
							 public plugin::HostGui,
							 public plugin::HostTimers,
							 public plugin::HostFileDescriptors
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			if (id == plugin::HostGui::extensionId() && !offerGui)
				return nullptr;
			return plugin::provide<plugin::HostGui, plugin::HostTimers, plugin::HostFileDescriptors>(this, id);
		}

		// HostGui
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			requestedWidth = width;
			requestedHeight = height;
			++resizes;
			return acceptResize && (resizeInCall == nullptr || resizeInCall->guiSetSize(width / 2, height / 2));
		}
		bool guiRequestShow() override { return true; }
		bool guiRequestHide() override { return true; }
		void guiClosed(bool /*destroyed*/) override {}
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}

		// HostTimers: ids from 1 on.
		uint32_t registerTimer(uint32_t periodMs) override
		{
			timers.emplace_back(++lastTimer, periodMs);
			return lastTimer;
		}
		bool unregisterTimer(uint32_t timerId) override
		{
			for (size_t i = 0; i < timers.size(); ++i)
			{
				if (timers[i].first == timerId)
				{
					timers.erase(timers.begin() + static_cast<std::ptrdiff_t>(i));
					return true;
				}
			}
			return false;
		}

		// HostFileDescriptors
		bool registerFileDescriptor(int fd, uint32_t flags) override
		{
			watches.emplace_back(fd, flags);
			return true;
		}
		bool modifyFileDescriptor(int /*fd*/, uint32_t /*flags*/) override { return false; }
		bool unregisterFileDescriptor(int fd) override
		{
			for (size_t i = 0; i < watches.size(); ++i)
			{
				if (watches[i].first == fd)
				{
					watches.erase(watches.begin() + static_cast<std::ptrdiff_t>(i));
					return true;
				}
			}
			return false;
		}

		bool offerGui = true;
		bool acceptResize = true;
		plugin::Gui* resizeInCall = nullptr; // sizes the editor itself, to half of what it asks for
		std::atomic<int> resizes{0};
		std::atomic<uint32_t> requestedWidth{0};
		std::atomic<uint32_t> requestedHeight{0};
		uint32_t lastTimer = 0;
		std::vector<std::pair<uint32_t, uint32_t>> timers; // id and period
		std::vector<std::pair<int, uint32_t>> watches;     // file descriptor and flags
	};

	// The adapter's format, the test module loaded, and an initialized instance of its plugin.
	struct EditorFixture
	{
		explicit EditorFixture(bool offerGui = true)
		{
			host.offerGui = offerGui;
			plugin = factory->create(factory->descriptor(0).id, host);
			REQUIRE(plugin != nullptr);
			REQUIRE(plugin->init());
			gui = plugin::extension<plugin::Gui>(*plugin);
			REQUIRE(gui != nullptr);
		}

		EditorHost host;
		std::unique_ptr<pluginhost::Format> format = pluginhost::makeVst3Format();
		std::unique_ptr<plugin::Factory> factory = format->load(GNUBASE_VST3_ADAPTERTEST);
		std::unique_ptr<plugin::Plugin> plugin;
		plugin::Gui* gui = nullptr;
	};

	// What the test plugin's view was told, in order.
	std::string viewLog(plugin::Plugin& plugin)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		// The log changes without telling the host, and a plugin in a host process has its texts kept until something
		// does. The text doesn't depend on the value, so one that wasn't asked for before gets the log as it is now.
		static double value = 0.0;
		value += 1.0;
		std::string text;
		REQUIRE(params->paramValueToText(ViewLog, value, text));
		return text;
	}

	void setParam(plugin::Plugin& plugin, Param param, double value)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		plugin::EventList in(4);
		plugin::EventList out(16);
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = param;
		event.value = value;
		REQUIRE(in.push(event));
		params->flushParams(in, out);
	}

	// The view asks its frame for 500 x 350, or a part of it, as if the user had opened a section of the editor.
	void askForSize(plugin::Plugin& plugin, double part = 1.0)
	{
		setParam(plugin, ViewResize, part);
	}

	void setAsk(plugin::Plugin& plugin, ViewAsk ask)
	{
		setParam(plugin, ViewAsks, static_cast<double>(ask) / AskOnThread);
	}

	std::pair<uint32_t, uint32_t> sizeOf(const plugin::Gui& gui)
	{
		uint32_t width = 0;
		uint32_t height = 0;
		REQUIRE(gui.guiSize(width, height));
		return {width, height};
	}

	using Size = std::pair<uint32_t, uint32_t>;

	bool contains(const std::string& text, const std::string& part)
	{
		return text.find(part) != std::string::npos;
	}

	template <typename Condition> bool eventually(Condition condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!condition())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return true;
	}

	class TestTimer final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Linux::ITimerHandler>>
	{
	public:
		void PLUGIN_API onTimer() override
		{
			++calls;
			if (stopIn != nullptr)
				stopIn->unregisterTimer(this);
		}

		int calls = 0;
		vst::Linux::IRunLoop* stopIn = nullptr;
	};

	class TestWatch final : public vst::U::ImplementsNonDestroyable<vst::U::Directly<vst::Linux::IEventHandler>>
	{
	public:
		void PLUGIN_API onFDIsSet(vst::Linux::FileDescriptor fd) override { ready.push_back(fd); }

		std::vector<int> ready;
	};
}

TEST_CASE("a VST3 plugin's editor is created, attached, sized and closed through the gui extension", "[integration]")
{
	EditorFixture fixture;
	plugin::Gui& gui = *fixture.gui;
	uint32_t width = 7;
	uint32_t height = 9;

	// VST3 editors are embedded; those on Wayland only on Linux.
	CHECK(gui.guiIsApiSupported(plugin::WindowApi::Win32, false));
	CHECK(gui.guiIsApiSupported(plugin::WindowApi::Cocoa, false));
	CHECK(gui.guiIsApiSupported(plugin::WindowApi::X11, false));
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Win32, true));
#ifdef __linux__
	CHECK(gui.guiIsApiSupported(plugin::WindowApi::Wayland, false));
#else
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Wayland, false));
#endif
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Wayland, true));
	CHECK(viewLog(*fixture.plugin) == "view;"); // one view for all questions and for guiCreate

	// Nothing works before the editor is created.
	CHECK(!gui.guiSetScale(2.0));
	CHECK(!gui.guiSize(width, height));
	CHECK(!gui.guiCanResize());
	CHECK(!gui.guiAdjustSize(width, height));
	CHECK(!gui.guiSetSize(300, 200));
	CHECK(!gui.guiSetParent(g_parent));
	CHECK(!gui.guiShow());
	CHECK(!gui.guiCreate(plugin::WindowApi::Win32, true));
	CHECK(width == 7);
	CHECK(height == 9);

	REQUIRE(gui.guiCreate(plugin::WindowApi::Win32, false));
	CHECK(!gui.guiCreate(plugin::WindowApi::Win32, false));
	CHECK(sizeOf(gui) == Size{400, 300});
	// Without a parent window there is nothing to show, and another kind of window is no parent.
	CHECK(!gui.guiShow());
	CHECK(!gui.guiSetTransient(g_parent));
	CHECK(!gui.guiSetParent({plugin::WindowApi::X11, 1234, {}}));
	CHECK(!gui.guiSetParent({plugin::WindowApi::Win32, 0, {}}));
	REQUIRE(gui.guiSetParent(g_parent));
	CHECK(gui.guiShow());
	CHECK(contains(viewLog(*fixture.plugin), "view;frame;attach=HWND:1234;"));

	// The view takes even widths from 200 x 100 on.
	CHECK(gui.guiCanResize());
	width = 301;
	height = 50;
	REQUIRE(gui.guiAdjustSize(width, height));
	CHECK(width == 300);
	CHECK(height == 100);
	CHECK(sizeOf(gui) == Size{400, 300});
	CHECK(!gui.guiSetSize(0, 100));
	REQUIRE(gui.guiSetSize(width, height));
	CHECK(sizeOf(gui) == Size{300, 100});

	// The view leaves its window before the frame goes, as it still needs the frame's run loop on Linux.
	CHECK(gui.guiHide());
	gui.guiDestroy();
	CHECK(contains(viewLog(*fixture.plugin), "size=300x100;removed;no frame;gone;"));
	CHECK(!gui.guiSize(width, height));
	gui.guiDestroy(); // nothing left to close

	// It opens again, with a new view. A new parent takes it out of the old one first.
	REQUIRE(gui.guiCreate(plugin::WindowApi::X11, false));
	REQUIRE(gui.guiSetParent({plugin::WindowApi::X11, 5, {}}));
	CHECK(sizeOf(gui) == Size{400, 300});
	CHECK(contains(viewLog(*fixture.plugin), "attach=X11EmbedWindowID:5;"));
	REQUIRE(gui.guiSetParent({plugin::WindowApi::X11, 6, {}}));

	// The plugin goes with its editor open: its controller aborts if the view is still there when it terminates.
	fixture.plugin = nullptr;
}

TEST_CASE("a VST3 editor's size requests reach the host and size the view in the same call", "[integration]")
{
	EditorFixture fixture;
	plugin::Gui& gui = *fixture.gui;
	EditorHost& host = fixture.host;
	REQUIRE(gui.guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(gui.guiSetParent(g_parent));

	SECTION("the view takes the size the host accepted")
	{
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 1);
		CHECK(host.requestedWidth == 500);
		CHECK(host.requestedHeight == 350);
		CHECK(contains(viewLog(*fixture.plugin), "size=500x350;asked=1;"));
		CHECK(sizeOf(gui) == Size{500, 350});
		// The size the host knows already is no request.
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 1);
		REQUIRE(gui.guiSetSize(250, 175));
		askForSize(*fixture.plugin, 0.5);
		CHECK(host.resizes == 1);
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 2);
		// The size of a closed editor says nothing about the next one's.
		gui.guiDestroy();
		REQUIRE(gui.guiCreate(plugin::WindowApi::Win32, false));
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 3);
	}
	SECTION("the size the host read is no request")
	{
		CHECK(sizeOf(gui) == Size{400, 300});
		REQUIRE(gui.guiSetScale(1.0));
		CHECK(host.resizes == 0);
		CHECK(contains(viewLog(*fixture.plugin), "asked=1;"));
	}
	SECTION("a view that reports the new size before it asks for it still reaches the host")
	{
		CHECK(sizeOf(gui) == Size{400, 300});
		setAsk(*fixture.plugin, AskAfterResizing);
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 1);
		CHECK(host.requestedWidth == 500);
		CHECK(host.requestedHeight == 350);
		askForSize(*fixture.plugin, 0.5);
		CHECK(host.resizes == 2);
		CHECK(host.requestedWidth == 250);
		CHECK(host.requestedHeight == 175);
		CHECK(sizeOf(gui) == Size{250, 175});
		CHECK(contains(viewLog(*fixture.plugin), "size=500x350;asked=1;size=250x175;asked=1;"));
	}
	SECTION("a request while the view takes a size it asked for is refused")
	{
		setAsk(*fixture.plugin, AskInOnSize);
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 1);
		CHECK(contains(viewLog(*fixture.plugin), "size=500x350;asked=0;asked=1;"));
		CHECK(sizeOf(gui) == Size{500, 350});
	}
	SECTION("a size the view asks for while it takes another one from the host stays the one the host knows")
	{
		setAsk(*fixture.plugin, AskInOnSize);
		REQUIRE(gui.guiSetSize(250, 175));
		CHECK(host.resizes == 1);
		CHECK(host.requestedWidth == 600);
		CHECK(host.requestedHeight == 400);
		setAsk(*fixture.plugin, AskPlain);
		askForSize(*fixture.plugin, 0.5); // 250 x 175
		CHECK(host.resizes == 2);
	}
	SECTION("a request from another thread is refused")
	{
		setAsk(*fixture.plugin, AskOnThread);
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 0);
		CHECK(contains(viewLog(*fixture.plugin), "asked=0;"));
		CHECK(sizeOf(gui) == Size{400, 300});
	}
	SECTION("the view keeps its size when the host refuses")
	{
		host.acceptResize = false;
		askForSize(*fixture.plugin);
		CHECK(host.resizes == 1);
		CHECK(contains(viewLog(*fixture.plugin), "asked=0;"));
		CHECK(sizeOf(gui) == Size{400, 300});
	}
	SECTION("a size the host sets in the call stays")
	{
		host.resizeInCall = &gui;
		askForSize(*fixture.plugin);
		CHECK(contains(viewLog(*fixture.plugin), "size=250x175;asked=1;"));
		CHECK(sizeOf(gui) == Size{250, 175});
	}
	SECTION("a new scale makes the view ask for its scaled size")
	{
		REQUIRE(gui.guiSetScale(2.0));
		CHECK(host.requestedWidth == 800);
		CHECK(host.requestedHeight == 600);
		CHECK(sizeOf(gui) == Size{800, 600});
		CHECK(!gui.guiSetScale(0.0));
	}
	SECTION("macOS scales views itself")
	{
		gui.guiDestroy();
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		CHECK(!gui.guiSetScale(2.0));
		CHECK(sizeOf(gui) == Size{400, 300});
	}
}

#ifdef __linux__
TEST_CASE("a VST3 view that shows nothing on Wayland isn't attached there, but on X11", "[integration]")
{
	EditorFixture fixture;
	plugin::Gui& gui = *fixture.gui;
	setParam(*fixture.plugin, ViewWayland, static_cast<double>(WaylandNothing) / WaylandAnimated);
	REQUIRE(gui.guiCreate(plugin::WindowApi::Wayland, false));
	CHECK(!gui.guiSetParent({plugin::WindowApi::Wayland, 1234, {}}));
	CHECK(!gui.guiShow());
	// It says that all went well, with a window and without one.
	CHECK(contains(viewLog(*fixture.plugin), "attach=WaylandSurfaceID:1234;attach=WaylandSurfaceID:0;removed;"));
	gui.guiDestroy(); // as the engine does before it tries X11
	REQUIRE(gui.guiCreate(plugin::WindowApi::X11, false));
	CHECK(gui.guiSetParent({plugin::WindowApi::X11, 5, {}}));
	CHECK(gui.guiShow());
}
#endif

TEST_CASE("a VST3 editor can't change its size in a host without editor windows", "[integration]")
{
	EditorFixture fixture(false);
	REQUIRE(fixture.gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(fixture.gui->guiSetParent(g_parent));
	askForSize(*fixture.plugin);
	CHECK(contains(viewLog(*fixture.plugin), "asked=0;"));
	CHECK(sizeOf(*fixture.gui) == Size{400, 300});
}

TEST_CASE("a VST3 plugin's editor passes through its plugin host process", "[integration]")
{
	EditorHost host;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({std::string("vst3:") + g_classId, GNUBASE_VST3_ADAPTERTEST, "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* gui = plugin::extension<plugin::Gui>(*remote);
	REQUIRE(gui != nullptr);
	CHECK(!gui->guiIsApiSupported(plugin::WindowApi::Win32, true));
	REQUIRE(gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiSetParent(g_parent));
	CHECK(gui->guiShow());
	CHECK(sizeOf(*gui) == Size{400, 300});
	askForSize(*remote);
	CHECK(eventually([&] { return host.resizes == 1; }));
	CHECK(host.requestedWidth == 500);
	CHECK(host.requestedHeight == 350);
	CHECK(sizeOf(*gui) == Size{500, 350});
#ifdef __linux__
	// The view's timer runs in the host process's main loop.
	CHECK(eventually([&] { return contains(viewLog(*remote), "tick;"); }));
#endif
	gui->guiDestroy();
	CHECK(contains(viewLog(*remote), "removed;no frame;gone;"));
}

#ifdef _WIN32
namespace
{
	// The frame window of a plugin's editor in its host process, or null.
	HWND frameOf(const plugin::remote::RemotePlugin& remote)
	{
		struct Search
		{
			const plugin::remote::RemotePlugin& remote;
			HWND found = nullptr;

			static BOOL CALLBACK visit(HWND window, LPARAM data)
			{
				auto& search = *reinterpret_cast<Search*>(data);
				wchar_t name[64] = {};
				GetClassNameW(window, name, 64);
				if (std::wstring_view(name) != L"GNUbasePluginEditor")
					return TRUE;
				DWORD process = 0;
				GetWindowThreadProcessId(window, &process);
				if (process != search.remote.host()->processId())
					return TRUE;
				wchar_t title[128] = {};
				GetWindowTextW(window, title, 128);
				if (utf8(title) != search.remote.descriptor().name)
					return TRUE;
				search.found = window;
				return FALSE;
			}
		};
		Search search{remote};
		EnumWindows(&Search::visit, reinterpret_cast<LPARAM>(&search));
		return search.found;
	}

	std::pair<uint32_t, uint32_t> contentOf(HWND window)
	{
		RECT content = {};
		GetClientRect(window, &content);
		return {static_cast<uint32_t>(content.right), static_cast<uint32_t>(content.bottom)};
	}
}

TEST_CASE("a VST3 editor opens in a frame window of its host process", "[integration]")
{
	EditorHost host;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({std::string("vst3:") + g_classId, GNUBASE_VST3_ADAPTERTEST, "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* gui = plugin::extension<plugin::Gui>(*remote);
	REQUIRE(gui != nullptr);
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
	CHECK(frameOf(*remote) == nullptr);
	REQUIRE(gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiShow());
	HWND frame = frameOf(*remote);
	REQUIRE(frame != nullptr);
	CHECK(IsWindowVisible(frame) != FALSE);
	CHECK(contentOf(frame) == Size{400, 300});
	CHECK(contains(viewLog(*remote), "attach=HWND:"));

	// The view's size request resizes the frame.
	askForSize(*remote);
	CHECK(eventually([&] { return host.resizes == 1; }));
	CHECK(eventually([&] { return contentOf(frame) == Size{500, 350}; }));

	// The editor hides and shows with its frame.
	REQUIRE(gui->guiHide());
	CHECK(IsWindowVisible(frame) == FALSE);
	REQUIRE(gui->guiShow());
	CHECK(IsWindowVisible(frame) != FALSE);

	gui->guiDestroy();
	CHECK(!IsWindow(frame));
}
#endif

TEST_CASE("a VST3 editor may take longer to create and attach than a quick call to its host process", "[integration]")
{
	EditorHost host;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.query = std::chrono::milliseconds(100);
	engine::plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({std::string("vst3:") + g_classId, GNUBASE_VST3_ADAPTERTEST, "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* gui = plugin::extension<plugin::Gui>(*remote);
	REQUIRE(gui != nullptr);
	// The host process takes requests in order, so the delay is set before the view is made, even if a busy machine
	// answers this one too late.
	setParam(*remote, ViewDelay, 0.3);
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, false)); // makes the view
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	CHECK(gui->guiSetParent(g_parent));
}

TEST_CASE("a VST3 editor's run loop uses the host's timers and file descriptor watches", "[unit]")
{
	EditorHost host;
	// Before the loop, which releases what is still registered when it goes.
	TestTimer timer;
	TestTimer other;
	TestWatch watch;
	pluginhost::vst3::RunLoop loop;
	CHECK(!loop.available());
	CHECK(loop.registerTimer(&timer, 20) == vst::kResultFalse); // no host yet
	CHECK(loop.registerEventHandler(&watch, 3) == vst::kResultFalse);
	loop.setHost(&host, &host);
	REQUIRE(loop.available());

	SECTION("timers")
	{
		CHECK(loop.registerTimer(nullptr, 20) == vst::kInvalidArgument);
		CHECK(loop.registerTimer(&timer, 0) == vst::kInvalidArgument);
		REQUIRE(loop.registerTimer(&timer, 20) == vst::kResultOk);
		REQUIRE(loop.registerTimer(&other, uint64_t{1} << 40) == vst::kResultOk);
		CHECK(host.timers == std::vector<std::pair<uint32_t, uint32_t>>{{1, 20}, {2, 0xffffffffU}});
		loop.timerFired(1);
		loop.timerFired(2);
		loop.timerFired(3); // not ours
		CHECK(timer.calls == 1);
		CHECK(other.calls == 1);
		// A handler may stop its timer in the call.
		timer.stopIn = &loop;
		loop.timerFired(1);
		CHECK(timer.calls == 2);
		CHECK(host.timers.size() == 1);
		loop.timerFired(1);
		CHECK(timer.calls == 2);
		CHECK(loop.unregisterTimer(&timer) == vst::kResultFalse);
	}
	SECTION("file descriptors")
	{
		CHECK(loop.registerEventHandler(nullptr, 3) == vst::kInvalidArgument);
		CHECK(loop.registerEventHandler(&watch, -1) == vst::kInvalidArgument);
		REQUIRE(loop.registerEventHandler(&watch, 3) == vst::kResultOk);
		REQUIRE(loop.registerEventHandler(&watch, 4) == vst::kResultOk);
		CHECK(loop.registerEventHandler(&watch, 4) == vst::kResultFalse); // watched already
		CHECK(host.watches ==
			std::vector<std::pair<int, uint32_t>>{{3, plugin::FileDescriptorRead}, {4, plugin::FileDescriptorRead}});
		loop.fileDescriptorReady(4, plugin::FileDescriptorRead);
		loop.fileDescriptorReady(5, plugin::FileDescriptorRead);
		CHECK(watch.ready == std::vector<int>{4});
		// The handler's descriptors go together.
		REQUIRE(loop.unregisterEventHandler(&watch) == vst::kResultOk);
		CHECK(host.watches.empty());
		CHECK(loop.unregisterEventHandler(&watch) == vst::kResultFalse);
	}
	SECTION("what a closed editor leaves behind goes")
	{
		REQUIRE(loop.registerTimer(&timer, 20) == vst::kResultOk);
		REQUIRE(loop.registerEventHandler(&watch, 3) == vst::kResultOk);
		loop.clear();
		CHECK(host.timers.empty());
		CHECK(host.watches.empty());
	}
	SECTION("other threads are refused")
	{
		vst::tresult registered = vst::kResultOk;
		vst::tresult watched = vst::kResultOk;
		std::thread(
			[&]
			{
				registered = loop.registerTimer(&timer, 20);
				watched = loop.registerEventHandler(&watch, 3);
			})
			.join();
		CHECK(registered == vst::kResultFalse);
		CHECK(watched == vst::kResultFalse);
		CHECK(host.timers.empty());
		CHECK(host.watches.empty());
	}
}
