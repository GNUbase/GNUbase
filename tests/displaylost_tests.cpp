// SPDX-License-Identifier: GPL-3.0-or-later
// What becomes of Kuhbeat when its display server goes away (#3408, docs/features/project-files.md): the watch of the
// connection, SDL's Wayland and X11 drivers on servers of the tests' own, and the whole app under KDE's compositor and
// an X server. The event itself is tested on every platform in shell_tests.cpp and projectfiles_tests.cpp.
#include "engine/engine.h"
#include "platform/process.h"
#include "testutils/environment.h"
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "testutils/xvfb.h"
#include "ui/displaywatch.h"
#include "ui/gpurenderer.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "uiapp.h"
#include "wayland/compositor.h"
#include "wayland/kwin.h"

#include <SDL3/SDL.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <httplib.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
	// The two ends of a connection: what the watch gets, and the server's.
	struct Connection
	{
		Connection() { REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()) == 0); }
		~Connection()
		{
			for (int& end : ends)
				closeEnd(end);
		}
		Connection(const Connection&) = delete;
		Connection& operator=(const Connection&) = delete;
		Connection(Connection&&) = delete;
		Connection& operator=(Connection&&) = delete;

		static void closeEnd(int& end)
		{
			if (end >= 0)
				close(end);
			end = -1;
		}

		std::array<int, 2> ends{-1, -1};
	};
}

TEST_CASE("the display watch tells once that the server closed the connection, then runs the rescue", "[unit]")
{
	Connection connection;
	std::promise<void> lost;
	std::promise<void> rescued;
	ui::DisplayWatch watch(connection.ends[0], [&lost] { lost.set_value(); }); // a second call would throw
	watch.setRescue(1ms, [&rescued] { rescued.set_value(); });
	Connection::closeEnd(connection.ends[0]);        // as SDL may: the watch has its own
	REQUIRE(write(connection.ends[1], "x", 1) == 1); // what the server sends is none of the watch's business
	CHECK_FALSE(watch.lost());
	Connection::closeEnd(connection.ends[1]);
	CHECK(watch.lost());
	CHECK(lost.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
	CHECK(rescued.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
}

TEST_CASE("the display watch runs no rescue when it ends in time", "[unit]")
{
	Connection connection;
	std::promise<void> lost;
	bool rescued = false;
	{
		ui::DisplayWatch watch(connection.ends[0], [&lost] { lost.set_value(); });
		watch.setRescue(std::chrono::hours(1), [&rescued] { rescued = true; });
		if (GENERATE(false, true)) // ends while it waits for the server, and for the rescue
		{
			Connection::closeEnd(connection.ends[1]);
			REQUIRE(lost.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
		}
	}
	CHECK_FALSE(rescued);
}

namespace
{
	// SDL's video driver for as long as a test runs, whatever the machine has a display for.
	struct VideoDriver
	{
		explicit VideoDriver(const char* name)
		{
			SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, name, SDL_HINT_OVERRIDE);
			SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR, "0"); // no window frames, which load GTK
		}
		~VideoDriver()
		{
			SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
			SDL_ResetHint(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR);
		}
		VideoDriver(const VideoDriver&) = delete;
		VideoDriver& operator=(const VideoDriver&) = delete;
		VideoDriver(VideoDriver&&) = delete;
		VideoDriver& operator=(VideoDriver&&) = delete;
	};

	// Opens two windows, ends their display server and checks that the shell quits as on a signal, and then draws no
	// more.
	void checkThatTheShellQuits(const char* name, const std::function<void()>& endServer)
	{
		const VideoDriver driver(name);
		ui::SdlWindowSystem windows;
		REQUIRE(ui::SdlWindowSystem::driver() == std::string(name));
		test::NullRenderer renderer{windows};
		const ui::RmlUi rmlui{windows};
		ui::Shell shell{windows, renderer};
		ui::WindowSpec spec;
		spec.size = {400, 300};
		const ui::WindowId main = shell.open(spec).id();
		shell.open(spec);
		bool asked = false;
		bool saved = false;
		shell.onQuitRequest([&asked](ui::Window&) { asked = true; });
		shell.onSignalQuit([&saved](ui::Window&) { saved = true; });
		shell.step(0ms);
		endServer();
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!saved && std::chrono::steady_clock::now() < deadline)
			shell.step(10ms);
		CHECK(saved);
		// The windows live on until the changes are saved.
		const int drawn = renderer.presents(main);
		shell.requestRender();
		shell.step(0ms);
		CHECK(renderer.presents(main) == drawn);
		CHECK_FALSE(asked);
		shell.quit();
	}
}

TEST_CASE("a Wayland compositor that goes away makes the shell quit as on a signal", "[integration]")
{
	const test::TempDir dir;
	const test::Environment runtimeDirectory{"XDG_RUNTIME_DIR", dir.path().string()};
	const test::Environment display{"WAYLAND_DISPLAY", test::Compositor::g_socket};
	std::optional<test::Compositor> compositor(std::in_place);
	checkThatTheShellQuits("wayland", [&compositor] { compositor.reset(); });
}

TEST_CASE("an X server that goes away makes the shell quit as on a signal", "[integration]")
{
	test::Xvfb server;
	const test::Environment display{"DISPLAY", server.name()};
	checkThatTheShellQuits("x11", [&server] { server.end(); });
}

#ifdef GNUBASE_APP

namespace
{
	// The app in a process of its own, on the display server the environment names.
	class App
	{
	public:
		App() : m_out(m_dir.path() / "out.txt"), m_errors(m_dir.path() / "errors.txt")
		{
			const test::Environment logs("XDG_STATE_HOME", m_dir.path().string());
			// Its standard output goes into a file, for the access token.
			m_process = platform::ChildProcess::start("/bin/sh",
				{"-c", "out=$1; shift; exec \"$@\" > \"$out\"", "sh", m_out.string(), GNUBASE_APP, "--audio", "dummy",
					"--settings", settings().string(), "--no-third-party-plugins", "--mcp-http"},
				m_errors);
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (tokenLine().empty())
			{
				if (!m_process.running())
					test::gpuUnavailable(ui::GpuUnavailable("the app doesn't start: " + test::readText(m_errors)));
				REQUIRE(std::chrono::steady_clock::now() < deadline);
				std::this_thread::sleep_for(10ms);
			}
		}

		std::filesystem::path settings() const { return m_dir.path() / "settings"; }

		// Calls one of its MCP tools, which must succeed.
		void call(const std::string& tool, const engine::Json& arguments)
		{
			const std::string out = test::readText(m_out);
			const std::string address = "http://127.0.0.1:";
			httplib::Client client("127.0.0.1", std::stoi(out.substr(out.find(address) + address.size())));
			client.set_read_timeout(test::g_waitTimeout);
			const engine::Json request = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
				{"params", {{"name", tool}, {"arguments", arguments}}}};
			const auto answer =
				client.Post("/mcp", {{"Authorization", "Bearer " + tokenLine()}}, request.dump(), "application/json");
			REQUIRE(answer);
			INFO(answer->body);
			REQUIRE_FALSE(engine::Json::parse(answer->body).at("result").value("isError", false));
		}

		// Waits until it ends; whether it did.
		bool ends() { return m_process.wait(test::g_waitTimeout).has_value(); }

	private:
		// The access token, once the whole line is there.
		std::string tokenLine() const
		{
			const std::string out = test::readText(m_out);
			const std::string title = "Access token: ";
			const size_t at = out.find(title);
			const size_t end = at == std::string::npos ? at : out.find('\n', at);
			return end == std::string::npos ? "" : out.substr(at + title.size(), end - at - title.size());
		}

		test::TempDir m_dir;
		std::filesystem::path m_out;
		std::filesystem::path m_errors;
		platform::ChildProcess m_process;
	};

	// Ends the app's display server, with an unchanged and with a changed project.
	void checkThatTheAppQuits(const std::function<void()>& endServer)
	{
		const bool changed = GENERATE(false, true);
		CAPTURE(changed);
		App app;
		if (changed)
			app.call("track_add", {{"type", "audio"}, {"name", "Unsaved"}});
		app.call("ui_windows", engine::Json::object()); // the UI runs
		endServer();
		REQUIRE(app.ends());

		const std::filesystem::path autoSave = app.settings() / "Auto Saves" / "Untitled1-01.bak";
		REQUIRE(std::filesystem::exists(autoSave) == changed);
		if (!changed)
			return;
		const test::TempDir recovered;
		engine::Engine engine(audio::makeBackends(), recovered.path());
		engine::Client client(engine);
		REQUIRE(client.call("project.load", {{"path", autoSave.u8string()}}).ok());
		const engine::Json tracks = client.call("project.get").value.at("tracks");
		REQUIRE(tracks.size() == 1);
		CHECK(tracks.at(0).at("name") == "Unsaved");
	}
}

TEST_CASE("when KDE's compositor goes away the app saves unsaved changes and quits", "[ui]")
{
	if (test::Kwin::program().empty())
		SKIP("KWin isn't installed");
	const test::TempDir runtime;
	const test::TempDir settings;
	const test::Environment runtimeDirectory{"XDG_RUNTIME_DIR", runtime.path().string()};
	const test::Environment configuration{"XDG_CONFIG_HOME", settings.path().string()};
	const test::Environment cache{"XDG_CACHE_HOME", settings.path().string()};
	const test::Environment bus{"DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (runtime.path() / "no-bus").string()};
	const test::Environment madeUpInput{"KWIN_WAYLAND_NO_PERMISSION_CHECKS", "1"};
	const test::Environment display{"WAYLAND_DISPLAY", test::Kwin::g_socket};
	const test::Environment driver{"SDL_VIDEO_DRIVER", "wayland"};
	test::Kwin kwin(1600, 1000, {});
	checkThatTheAppQuits([&kwin] { kwin.end(); });
}

TEST_CASE("when the X server goes away the app saves unsaved changes and quits", "[ui]")
{
	test::Xvfb server;
	const test::TempDir runtime;
	const test::Environment cache{"XDG_CACHE_HOME", runtime.path().string()};
	const test::Environment bus{"DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (runtime.path() / "no-bus").string()};
	const test::Environment display{"DISPLAY", server.name()};
	const test::Environment driver{"SDL_VIDEO_DRIVER", "x11"};
	checkThatTheAppQuits([&server] { server.end(); });
}

#endif
