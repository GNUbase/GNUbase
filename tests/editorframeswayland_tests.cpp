// SPDX-License-Identifier: GPL-3.0-or-later
// The frame windows of the plugin host process on Wayland (#69, docs/features/plugin-editor-windows.md) with a VST3
// editor in them, against a compositor of the tests' own (wayland/compositor.h), without a screen.
#include "engine/plugins/hostmanager.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "testutils/testutils.h"
#include "vst3adapter/adaptertest.h"
#include "wayland/compositor.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
#endif

using namespace gnubase;
using namespace std::chrono_literals;
using namespace gnubase::tests::vst3adapter;

namespace
{
	using Size = std::pair<uint32_t, uint32_t>;
	using Views = std::vector<std::pair<int, int>>;

	// The engine's side of the editor: what the host process reports.
	class EditorHost final : public plugin::Host, public plugin::HostGui
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostGui>(this, id); }

		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			const std::scoped_lock lock(m_mutex);
			m_sizes.emplace_back(width, height);
			return true;
		}
		bool guiRequestShow() override { return true; }
		bool guiRequestHide() override { return true; }
		void guiClosed(bool destroyed) override { closed = destroyed ? 2 : 1; }
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}

		std::vector<Size> sizes() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_sizes;
		}

		std::atomic<int> closed{0}; // 1: closed, 2: closed and destroyed

	private:
		mutable std::mutex m_mutex;
		std::vector<Size> m_sizes;
	};

	// An environment variable for as long as a test runs.
	class Environment
	{
	public:
		Environment(const char* name, const std::string& value) : m_name(name)
		{
			if (const char* before = std::getenv(name))
				m_before = before;
			setenv(name, value.c_str(), 1);
		}
		~Environment()
		{
			if (m_before)
				setenv(m_name, m_before->c_str(), 1);
			else
				unsetenv(m_name);
		}
		Environment(const Environment&) = delete;
		Environment& operator=(const Environment&) = delete;
		Environment(Environment&&) = delete;
		Environment& operator=(Environment&&) = delete;

	private:
		const char* m_name;
		std::optional<std::string> m_before;
	};

	// The VST3 plugin of the adapter tests in a host process that shows its editors on a new compositor.
	struct Fixture
	{
		explicit Fixture(bool titleBars = true) : compositor(titleBars), manager(options())
		{
			manager.setVisibleEditors(true);
			remote = manager.create({std::string("vst3:") + g_classId, GNUBASE_VST3_ADAPTERTEST, "GNUbase"}, &host);
			REQUIRE(remote->init());
			gui = plugin::extension<plugin::Gui>(*remote);
			REQUIRE(gui != nullptr);
		}

		static engine::plugins::HostManager::Options options()
		{
			engine::plugins::HostManager::Options options;
			options.executable = GNUBASE_PLUGINHOST;
			return options;
		}

		// The frame once it is as the condition wants it; what it is after a while otherwise.
		std::optional<test::Compositor::Shown> frame(
			const std::function<bool(const std::optional<test::Compositor::Shown>&)>& condition)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			for (;;)
			{
				std::optional<test::Compositor::Shown> shown = compositor.shown(remote->descriptor().name);
				if (condition(shown) || std::chrono::steady_clock::now() > deadline)
					return shown;
				std::this_thread::sleep_for(5ms);
			}
		}
		// Whether the frame and the view in it get the size.
		bool sized(int width, int height)
		{
			const auto wanted = [&](const std::optional<test::Compositor::Shown>& shown)
			{
				return shown && shown->width == width && shown->height == height &&
					shown->views == Views{{width, height}};
			};
			return wanted(frame(wanted));
		}
		bool inFrontOf(const std::string& title)
		{
			const auto wanted = [&](const std::optional<test::Compositor::Shown>& shown)
			{ return shown && shown->parent == title; };
			return wanted(frame(wanted));
		}
		bool gone()
		{
			return !frame([](const std::optional<test::Compositor::Shown>& shown) { return !shown; });
		}

		void open()
		{
			REQUIRE(gui->guiIsApiSupported(plugin::WindowApi::Wayland, false));
			REQUIRE(gui->guiCreate(plugin::WindowApi::Wayland, false));
			REQUIRE(gui->guiSetTransient({plugin::WindowApi::Wayland, 0, compositor.exportWindow("Project")}));
			REQUIRE(gui->guiShow());
			REQUIRE(sized(400, 300));
		}

		Size editorSize() const
		{
			Size size;
			REQUIRE(gui->guiSize(size.first, size.second));
			return size;
		}

		test::TempDir dir;
		Environment runtimeDirectory{"XDG_RUNTIME_DIR", dir.path().string()};
		Environment display{"WAYLAND_DISPLAY", test::Compositor::g_socket};
		test::Compositor compositor;
		EditorHost host;
		engine::plugins::HostManager manager;
		std::unique_ptr<plugin::remote::RemotePlugin> remote;
		plugin::Gui* gui = nullptr;
	};
}

TEST_CASE("an embedded VST3 editor opens in a Wayland frame window of its host process", "[integration]")
{
	Fixture f;
	f.open();
	const std::optional<test::Compositor::Shown> shown = f.compositor.shown(f.remote->descriptor().name);
	REQUIRE(shown.has_value());
	CHECK(shown.value_or(test::Compositor::Shown()).parent == "Project");
	CHECK(shown.value_or(test::Compositor::Shown()).titleBar);
	CHECK(shown.value_or(test::Compositor::Shown()).most == std::pair(0, 0)); // the user can resize it

	// The engine and the plugin resize it. Only the plugin's wish is reported.
	REQUIRE(f.gui->guiSetSize(800, 600));
	CHECK(f.sized(800, 600));
	plugin::EventList in(1);
	plugin::Event event;
	event.type = plugin::EventType::ParamValue;
	event.param = ViewResize;
	event.value = 1.0;
	in.push(event);
	plugin::EventList out(1);
	plugin::extension<plugin::Params>(*f.remote)->flushParams(in, out);
	CHECK(f.sized(500, 350));
	CHECK(f.host.sizes() == std::vector<Size>{{500, 350}});

	// Hidden and shown again, it is the same as before.
	REQUIRE(f.gui->guiHide());
	CHECK(f.gone());
	REQUIRE(f.gui->guiShow());
	CHECK(f.sized(500, 350));
	CHECK(f.inFrontOf("Project"));

	f.gui->guiDestroy();
	CHECK(f.gone());
	f.open(); // again, over the connection that is still there
}

TEST_CASE("resizing and closing a Wayland frame reaches the plugin and the engine", "[integration]")
{
	Fixture f;
	f.open();
	const std::string title = f.remote->descriptor().name;

	// The frame goes to the size the view takes: even widths from 200 x 100 on.
	f.compositor.resize(title, 451, 50);
	CHECK(f.sized(450, 100));
	CHECK(f.editorSize() == Size(450, 100));
	CHECK(f.host.sizes() == std::vector<Size>{{450, 100}});

	f.compositor.close(title);
	CHECK(f.gone());
	CHECK(f.host.closed == 1); // reported before the frame hid, for the engine to destroy the editor
}

TEST_CASE("a Wayland editor closes when the compositor ends the connection, and opens again", "[integration]")
{
	Fixture f;
	f.open();
	f.compositor.dropClients();
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (f.host.closed == 0 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(5ms);
	CHECK(f.host.closed == 1);
	f.gui->guiDestroy(); // as the engine does then
	f.open();
	CHECK(f.inFrontOf("Project"));
}

TEST_CASE("an open Wayland editor follows the window that the engine names", "[integration]")
{
	Fixture f;
	f.open();
	f.manager.setEditorOwner(f.compositor.exportWindow("Mixer"));
	CHECK(f.inFrontOf("Mixer"));
	f.manager.setEditorOwner({});
	CHECK(f.inFrontOf({}));
	f.gui->guiDestroy();
	f.manager.setEditorOwner(f.compositor.exportWindow("Mixer")); // no editor is left to tell
	f.manager.run([] {}).get();
	CHECK(f.gone());
}

TEST_CASE("an editor doesn't open on a Wayland compositor without title bars", "[integration]")
{
	// The engine then opens it on X11, where the frame gets one.
	const Fixture f(false);
	CHECK(!f.gui->guiCreate(plugin::WindowApi::Wayland, false));
}
