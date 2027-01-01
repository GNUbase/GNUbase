// SPDX-License-Identifier: GPL-3.0-or-later
// What becomes of Kuhbeat when its display server goes away (#3408, docs/features/project-files.md): the watch of the
// connection, and the whole app under KDE's compositor and an X server. wayland_tests.cpp has SDL's Wayland driver on a
// compositor of the tests' own, and shell_tests.cpp and projectfiles_tests.cpp the event itself on every platform.
#include "engine/engine.h"
#include "platform/process.h"
#include "testutils/environment.h"
#include "testutils/testutils.h"
#include "testutils/xvfb.h"
#include "ui/displaywatch.h"
#include "ui/gpurenderer.h"
#include "uiapp.h"
#include "wayland/kwin.h"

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

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
	// The two ends of a connection: what the watch gets, and the server's.
	struct Connection
	{
		explicit Connection(bool tcp = false)
		{
			if (tcp)
				connectTcp();
			else
				REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()) == 0);
		}
		~Connection()
		{
			for (int& end : ends)
				closeEnd(end);
		}
		Connection(const Connection&) = delete;
		Connection& operator=(const Connection&) = delete;
		Connection(Connection&&) = delete;
		Connection& operator=(Connection&&) = delete;

		// As to an X server on another machine, here over the loopback interface.
		void connectTcp()
		{
			int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // the system chooses the port
			socklen_t size = sizeof(address);
			auto* const generic = reinterpret_cast<sockaddr*>(&address);
			CHECK(bind(listener, generic, size) == 0);
			CHECK(listen(listener, 1) == 0);
			CHECK(getsockname(listener, generic, &size) == 0);
			ends[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			CHECK(connect(ends[0], generic, size) == 0);
			ends[1] = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
			closeEnd(listener);
			REQUIRE(ends[1] >= 0);
		}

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
	const bool tcp = GENERATE(false, true);
	CAPTURE(tcp);
	Connection connection(tcp);
	std::promise<void> lost;
	std::promise<void> rescued;
	ui::DisplayWatch watch(connection.ends[0], [&lost] { lost.set_value(); }); // a second call would throw
	watch.setRescue(1ms, [&rescued] { rescued.set_value(); });
	Connection::closeEnd(connection.ends[0]);        // as SDL may: the watch has its own
	REQUIRE(write(connection.ends[1], "x", 1) == 1); // what the server sends is none of the watch's business
	CHECK(!watch.lost());
	Connection::closeEnd(connection.ends[1]);
	CHECK(lost.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
	CHECK(watch.lost());
	CHECK(rescued.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
}

TEST_CASE("the display watch runs a rescue that it gets after the connection was lost", "[unit]")
{
	Connection connection;
	std::promise<void> lost;
	std::promise<void> rescued;
	ui::DisplayWatch watch(connection.ends[0], [&lost] { lost.set_value(); });
	Connection::closeEnd(connection.ends[1]);
	REQUIRE(lost.get_future().wait_for(test::g_waitTimeout) == std::future_status::ready);
	std::this_thread::sleep_for(20ms); // no wait for a result: a watch that ends without a rescue has the time to
	watch.setRescue(1ms, [&rescued] { rescued.set_value(); });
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
	CHECK(!rescued);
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
				{"-c", R"(out=$1; shift; exec "$@" > "$out")", "sh", m_out.string(), GNUBASE_APP, "--audio", "dummy",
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

		// Calls one of its MCP tools, which must succeed, and returns its result.
		engine::Json call(const std::string& tool, const engine::Json& arguments)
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
			const engine::Json result = engine::Json::parse(answer->body).at("result");
			REQUIRE(!result.value("isError", false));
			return result.value("structuredContent", engine::Json::object());
		}

		// Waits until it ends, and returns its exit code, or nothing if it still runs.
		std::optional<int> exitCode() { return m_process.wait(test::g_waitTimeout); }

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

	// Ends the app's display server, with an unchanged project and with a changed one that records.
	void checkThatTheAppQuits(const std::function<void()>& endServer)
	{
		const bool changed = GENERATE(false, true);
		CAPTURE(changed);
		App app;
		if (changed)
		{
			app.call("settings_set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
			const engine::Json added = app.call("track_add", {{"type", "audio"}, {"name", "Unsaved"}});
			app.call("channel_set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
			app.call("transport_record", engine::Json::object());
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (app.call("recording_get", engine::Json::object()).at("tracks").empty())
			{
				REQUIRE(std::chrono::steady_clock::now() < deadline);
				std::this_thread::sleep_for(10ms);
			}
		}
		app.call("ui_windows", engine::Json::object()); // the UI runs
		endServer();
		REQUIRE(app.exitCode() == 0);

		const std::filesystem::path autoSave = app.settings() / "Auto Saves" / "Untitled1-01.bak";
		REQUIRE(std::filesystem::exists(autoSave) == changed);
		if (!changed)
			return;
		const test::TempDir recovered;
		engine::Engine engine(audio::makeBackends(), recovered.path());
		engine::Client client(engine);
		REQUIRE(client.call("project.load", {{"path", autoSave.u8string()}}).ok());
		const engine::Json project = client.call("project.get").value;
		REQUIRE(project.at("tracks").size() == 1);
		CHECK(project.at("tracks").at(0).at("name") == "Unsaved");
		CHECK(project.at("audioEvents").size() == 1); // the take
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
