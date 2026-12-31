// SPDX-License-Identifier: GPL-3.0-or-later
// The Head Tracking window (#190, docs/features/head-tracking.md, reference manual pp. 862-863), driven through the
// app's automation API: Studio > Head Tracking (window.headTracking) opens it, and it sets the orientation, the
// tracking device and its OSC server's port, resets and recenters, and follows what the OSC server receives. Its texts
// come from the string table, so in pseudo mode it shows no untranslated text.
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace gnubase;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
#ifdef _WIN32
	using Socket = SOCKET;
	constexpr Socket g_badSocket = INVALID_SOCKET;

	void closeSocket(Socket socket)
	{
		closesocket(socket);
	}

	void startNetwork()
	{
		static const bool started = []
		{
			WSADATA data{};
			return WSAStartup(MAKEWORD(2, 2), &data) == 0;
		}();
		(void)started;
	}
#else
	using Socket = int;
	constexpr Socket g_badSocket = -1;

	void closeSocket(Socket socket)
	{
		::close(socket);
	}

	void startNetwork()
	{
	}
#endif

	Socket openUdpSocket(int port)
	{
		startNetwork();
		const Socket socket = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (socket == g_badSocket)
			return g_badSocket;
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(static_cast<uint16_t>(port));
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
		{
			closeSocket(socket);
			return g_badSocket;
		}
		return socket;
	}

	int boundPort(Socket socket)
	{
		sockaddr_in address{};
#ifdef _WIN32
		int length = sizeof(address);
#else
		socklen_t length = sizeof(address);
#endif
		if (::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0)
			return 0;
		return static_cast<int>(ntohs(address.sin_port));
	}

	int freeUdpPort()
	{
		const Socket socket = openUdpSocket(0);
		if (socket == g_badSocket)
			return 0;
		const int port = boundPort(socket);
		closeSocket(socket);
		return port;
	}

	// A UDP port another program holds, as another OSC server or a test does.
	struct HeldPort
	{
		HeldPort() : socket(openUdpSocket(0))
		{
			if (socket != g_badSocket)
				port = boundPort(socket);
		}

		~HeldPort()
		{
			if (socket != g_badSocket)
				closeSocket(socket);
		}

		HeldPort(const HeldPort&) = delete;
		HeldPort& operator=(const HeldPort&) = delete;

		Socket socket = g_badSocket;
		int port = 0;
	};

	void appendString(std::vector<uint8_t>& out, const std::string& text)
	{
		out.insert(out.end(), text.begin(), text.end());
		out.push_back(0);
		while (out.size() % 4 != 0)
			out.push_back(0);
	}

	void appendFloat(std::vector<uint8_t>& out, float value)
	{
		uint32_t bits = 0;
		std::memcpy(&bits, &value, sizeof(bits));
		for (int shift = 24; shift >= 0; shift -= 8)
			out.push_back(static_cast<uint8_t>((bits >> shift) & 0xffU));
	}

	// /head_pose with ",fff": pitch, yaw and roll in degrees.
	std::vector<uint8_t> headPose(double pitch, double yaw, double roll)
	{
		std::vector<uint8_t> out;
		appendString(out, "/head_pose");
		appendString(out, ",fff");
		appendFloat(out, static_cast<float>(pitch));
		appendFloat(out, static_cast<float>(yaw));
		appendFloat(out, static_cast<float>(roll));
		return out;
	}

	bool sendUdp(int port, const std::vector<uint8_t>& packet)
	{
		startNetwork();
		const Socket socket = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (socket == g_badSocket)
			return false;
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(static_cast<uint16_t>(port));
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		const auto sent = ::sendto(socket, reinterpret_cast<const char*>(packet.data()),
			static_cast<int>(packet.size()), 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
		closeSocket(socket);
		return sent == static_cast<int>(packet.size());
	}

	Json elements(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool disabled(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		return element(app, window, selector).value("attributes", Json::object()).contains("disabled");
	}

	double valueOf(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		return std::stod(element(app, window, selector).at("attributes").value("value", std::string("0")));
	}

	void click(test::UiApp& app, ui::WindowId window, const std::string& selector, int count = 1)
	{
		INFO(selector);
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Types a number into a value field, whose double click edits it.
	void enter(test::UiApp& app, ui::WindowId window, const std::string& selector, const std::string& text)
	{
		click(app, window, selector, 2);
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}

	void choose(test::UiApp& app, ui::WindowId window, const std::string& selector, const std::string& value)
	{
		click(app, window, selector);
		const Json options = element(app, window, selector).at("options");
		size_t current = 0;
		size_t target = 0;
		for (size_t i = 0; i < options.size(); ++i)
		{
			if (options[i].at("selected") == true)
				current = i;
			if (options[i].at("value") == value)
				target = i;
		}
		for (size_t i = target; i < current; ++i)
			app.ui().key(window, "Up");
		for (size_t i = current; i < target; ++i)
			app.ui().key(window, "Down");
		app.ui().key(window, "Enter");
		app.shell().step(std::chrono::milliseconds(0));
	}

	std::string documentTitle(test::UiApp& app, const std::string& file)
	{
		const Json windows = app.ui().windows().at("windows");
		Json found = Json::array();
		for (const Json& window : windows)
			for (const Json& document : window.at("documents"))
				if (std::filesystem::u8path(document.at("source").get<std::string>()).filename() == file)
					found.push_back(document.at("title"));
		INFO(found.dump());
		REQUIRE(found.size() == 1);
		return found[0].get<std::string>();
	}
}

TEST_CASE("Studio > Head Tracking opens the Head Tracking window and sets the orientation and OSC server", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	const int firstPort = freeUdpPort();
	const int secondPort = freeUdpPort();
	REQUIRE(firstPort > 0);
	REQUIRE(secondPort > 0);
	app.call("settings.set", {{"values", {{"headTracking.port", firstPort}}}});

	CHECK(app.ui().dom(std::nullopt, "#studio-menu menuitem[command='window.headTracking']", 0).at("elements").size() ==
		1);
	app.keys().run("window.headTracking", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().headTrackingWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().headTrackingWindow();
	const auto headTracking = [&app] { return app.call("headTracking.get"); };
	const auto field = [&](const std::string& id) { return valueOf(app, window, id); };

	// The manual controls, with no tracking device chosen yet.
	CHECK(field("#head-tracking-yaw") == Approx(0.0));
	CHECK(field("#head-tracking-pitch") == Approx(0.0));
	CHECK(field("#head-tracking-roll") == Approx(0.0));
	CHECK(field("#head-tracking-port") == firstPort);
	CHECK(element(app, window, "#head-tracking-device").at("value") == "none");
	CHECK(disabled(app, window, "#head-tracking-recenter"));
	CHECK(disabled(app, window, "#head-tracking-port"));

	enter(app, window, "#head-tracking-yaw", "30");
	REQUIRE(app.waitUntil([&] { return headTracking().at("yaw") == Approx(30.0); }));
	enter(app, window, "#head-tracking-pitch", "-20");
	REQUIRE(app.waitUntil([&] { return headTracking().at("pitch") == Approx(-20.0); }));
	enter(app, window, "#head-tracking-roll", "15");
	REQUIRE(app.waitUntil([&] { return headTracking().at("roll") == Approx(15.0); }));
	CHECK(field("#head-tracking-yaw") == Approx(30.0));
	CHECK(field("#head-tracking-pitch") == Approx(-20.0));
	CHECK(field("#head-tracking-roll") == Approx(15.0));

	click(app, window, "#head-tracking-reset");
	REQUIRE(app.waitUntil([&] { return std::abs(headTracking().at("yaw").get<double>()) < 0.01; }));
	CHECK(headTracking().at("pitch") == Approx(0.0).margin(0.01));
	CHECK(headTracking().at("roll") == Approx(0.0).margin(0.01));
	REQUIRE(app.waitUntil([&] { return std::abs(field("#head-tracking-yaw")) < 0.01; }));
	CHECK(field("#head-tracking-pitch") == Approx(0.0).margin(0.01));
	CHECK(field("#head-tracking-roll") == Approx(0.0).margin(0.01));

	// The OSC server as the tracking device: Recenter and Port become available, and the orientation follows what
	// the server receives.
	choose(app, window, "#head-tracking-device", "osc");
	REQUIRE(
		app.waitUntil([&] { return headTracking().at("device") == "osc" && headTracking().at("listening") == true; }));
	CHECK(!disabled(app, window, "#head-tracking-recenter"));
	CHECK(!disabled(app, window, "#head-tracking-port"));
	REQUIRE(sendUdp(firstPort, headPose(10.0, 90.0, -20.0)));
	REQUIRE(app.waitUntil([&] { return std::abs(headTracking().at("yaw").get<double>() - 90.0) < 0.5; }));
	REQUIRE(app.waitUntil([&] { return std::abs(field("#head-tracking-yaw") - 90.0) < 0.5; }));
	CHECK(field("#head-tracking-pitch") == Approx(10.0).margin(0.5));
	CHECK(field("#head-tracking-roll") == Approx(-20.0).margin(0.5));

	click(app, window, "#head-tracking-recenter");
	REQUIRE(app.waitUntil([&] { return std::abs(headTracking().at("yaw").get<double>()) < 0.01; }));
	CHECK(headTracking().at("pitch") == Approx(10.0).margin(0.01));
	REQUIRE(app.waitUntil([&] { return std::abs(field("#head-tracking-yaw")) < 0.01; }));
	CHECK(field("#head-tracking-pitch") == Approx(10.0).margin(0.01));
	CHECK(field("#head-tracking-roll") == Approx(-20.0).margin(0.01));

	click(app, window, "#head-tracking-reset");
	REQUIRE(app.waitUntil([&] { return std::abs(headTracking().at("pitch").get<double>()) < 0.01; }));
	REQUIRE(app.waitUntil([&] { return std::abs(field("#head-tracking-roll")) < 0.01; }));

	// A new port moves the OSC server there.
	enter(app, window, "#head-tracking-port", std::to_string(secondPort));
	REQUIRE(app.waitUntil(
		[&] { return headTracking().at("port") == secondPort && headTracking().at("listening") == true; }));
	CHECK(field("#head-tracking-port") == secondPort);
	CHECK(!disabled(app, window, "#head-tracking-port"));

	// Without a tracking device the manual controls still turn the field, and Recenter and Port are unavailable.
	choose(app, window, "#head-tracking-device", "none");
	REQUIRE(app.waitUntil(
		[&] { return headTracking().at("device") == "none" && headTracking().at("listening") == false; }));
	CHECK(disabled(app, window, "#head-tracking-recenter"));
	CHECK(disabled(app, window, "#head-tracking-port"));

	app.keys().run("window.headTracking", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&] { return app.shell().find(window) == nullptr; }));
}

TEST_CASE("the Head Tracking window says when the OSC server can't listen on its port", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	HeldPort held;
	REQUIRE(held.socket != g_badSocket);
	REQUIRE(held.port > 0);
	const int freePort = freeUdpPort();
	REQUIRE(freePort > 0);
	REQUIRE(freePort != held.port);
	app.call("settings.set", {{"values", {{"headTracking.port", freePort}}}});
	app.keys().run("window.headTracking", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().headTrackingWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().headTrackingWindow();
	const auto headTracking = [&app] { return app.call("headTracking.get"); };
	const auto message = [&] { return element(app, window, "#head-tracking-message").value("text", std::string()); };

	choose(app, window, "#head-tracking-device", "osc");
	REQUIRE(app.waitUntil([&] { return headTracking().at("listening") == true; }));
	CHECK(message().empty());

	// Another program holds the port: the server can't listen, and the window says so below the rows.
	enter(app, window, "#head-tracking-port", std::to_string(held.port));
	REQUIRE(app.waitUntil(
		[&] { return headTracking().at("port") == held.port && headTracking().at("listening") == false; }));
	REQUIRE(app.waitUntil([&] { return !message().empty(); }));
	CHECK_THAT(message(), ContainsSubstring("OSC server"));
	CHECK_THAT(message(), ContainsSubstring(std::to_string(held.port)));
	const Json rows = element(app, window, "#head-tracking").at("box");
	const Json port = element(app, window, "#head-tracking-port").at("box");
	const Json notice = element(app, window, "#head-tracking-message").at("box");
	CHECK(notice.at("y").get<int>() >= static_cast<int>(port.at("y").get<double>() + port.at("height").get<double>()));
	CHECK(notice.at("y").get<int>() >= rows.at("y").get<int>() + rows.at("height").get<int>());
	CHECK(notice.at("height").get<int>() > 0);

	// A free port lets it listen, and the message goes.
	enter(app, window, "#head-tracking-port", std::to_string(freePort));
	REQUIRE(
		app.waitUntil([&] { return headTracking().at("port") == freePort && headTracking().at("listening") == true; }));
	REQUIRE(app.waitUntil([&] { return message().empty(); }));
}

TEST_CASE("the Head Tracking window has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	HeldPort held;
	REQUIRE(held.socket != g_badSocket);
	REQUIRE(held.port > 0);
	app.call("settings.set", {{"values", {{"headTracking.port", held.port}, {"headTracking.device", "osc"}}}});
	app.keys().run("window.headTracking", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().headTrackingWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().headTrackingWindow();
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#head-tracking").empty(); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json notice = elements(app, window, "#head-tracking-message");
			return notice.size() == 1 && !notice[0].value("text", std::string()).empty();
		}));
	CHECK(test::translated(documentTitle(app, "head-tracking.rml")));
	for (const char* selector : {"#head-tracking", "#head-tracking-message"})
	{
		INFO(selector);
		const Json root = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(root.size() == 1);
		INFO(root[0].dump());
		CHECK(test::translatedTree(root[0]));
	}
}
