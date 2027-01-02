// SPDX-License-Identifier: GPL-3.0-or-later
// Head tracking (#190, reference manual pp. 862-866): OSC input and its formats, and the orientation state the
// Ambisonics decoder turns the sound field with.
#include "engine/audio/headtracking.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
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

using namespace gnubase::engine;
using Catch::Approx;

namespace
{
	struct OscArg
	{
		char type = 'f';
		double value = 0.0;
	};

	OscArg floatArg(double value)
	{
		return {'f', value};
	}

	OscArg intArg(int value)
	{
		return {'i', static_cast<double>(value)};
	}

	void appendString(std::vector<uint8_t>& out, const std::string& text)
	{
		out.insert(out.end(), text.begin(), text.end());
		out.push_back(0);
		while (out.size() % 4 != 0)
			out.push_back(0);
	}

	void appendInt(std::vector<uint8_t>& out, int32_t value)
	{
		const auto bits = static_cast<uint32_t>(value);
		for (int shift = 24; shift >= 0; shift -= 8)
			out.push_back(static_cast<uint8_t>((bits >> shift) & 0xffU));
	}

	void appendFloat(std::vector<uint8_t>& out, float value)
	{
		uint32_t bits = 0;
		std::memcpy(&bits, &value, sizeof(bits));
		for (int shift = 24; shift >= 0; shift -= 8)
			out.push_back(static_cast<uint8_t>((bits >> shift) & 0xffU));
	}

	std::vector<uint8_t> oscMessage(const std::string& address, std::initializer_list<OscArg> args)
	{
		std::vector<uint8_t> out;
		appendString(out, address);
		std::string tags = ",";
		for (const OscArg& arg : args)
			tags.push_back(arg.type);
		appendString(out, tags);
		for (const OscArg& arg : args)
		{
			if (arg.type == 'i')
				appendInt(out, static_cast<int32_t>(arg.value));
			else
				appendFloat(out, static_cast<float>(arg.value));
		}
		return out;
	}

	bool parse(const std::vector<uint8_t>& packet, HeadOrientation& orientation)
	{
		return parseHeadTrackingOsc(packet.data(), packet.size(), orientation);
	}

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

	int freeUdpPort()
	{
		startNetwork();
		const Socket socket = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (socket == g_badSocket)
			return 0;
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = 0;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
		{
			closeSocket(socket);
			return 0;
		}
#ifdef _WIN32
		int length = sizeof(address);
#else
		socklen_t length = sizeof(address);
#endif
		if (::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0)
		{
			closeSocket(socket);
			return 0;
		}
		closeSocket(socket);
		return static_cast<int>(ntohs(address.sin_port));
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

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	void waitFor(Client& client, const std::function<bool(const Json&)>& condition)
	{
		const auto until = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		Json state;
		for (;;)
		{
			state = run(client, "headTracking.get");
			if (condition(state))
				return;
			if (std::chrono::steady_clock::now() >= until)
			{
				INFO(state.dump());
				FAIL("the condition did not hold in time");
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
}

TEST_CASE("the simple HeadPose OSC message of p. 863 sets pitch, yaw and roll", "[unit]")
{
	HeadOrientation orientation;
	REQUIRE(parse(oscMessage("/head_pose", {floatArg(10.0), floatArg(20.0), floatArg(30.0)}), orientation));
	CHECK(orientation.pitch == Approx(10.0));
	CHECK(orientation.yaw == Approx(20.0));
	CHECK(orientation.roll == Approx(30.0));
}

TEST_CASE("the complex HeadPose OSC message of p. 863 sets pitch, yaw and roll after the position", "[unit]")
{
	HeadOrientation orientation;
	// A user id, a position and then pitch, yaw and roll.
	REQUIRE(parse(
		oscMessage("/head_pose",
			{intArg(7), floatArg(1.0), floatArg(2.0), floatArg(3.0), floatArg(40.0), floatArg(50.0), floatArg(60.0)}),
		orientation));
	CHECK(orientation.pitch == Approx(40.0));
	CHECK(orientation.yaw == Approx(50.0));
	CHECK(orientation.roll == Approx(60.0));
}

TEST_CASE("the rotation OSC message of p. 863 sets pitch, yaw and roll", "[unit]")
{
	HeadOrientation orientation;
	REQUIRE(parse(oscMessage("/rotation", {floatArg(-5.0), floatArg(15.0), floatArg(25.0)}), orientation));
	CHECK(orientation.pitch == Approx(-5.0));
	CHECK(orientation.yaw == Approx(15.0));
	CHECK(orientation.roll == Approx(25.0));
}

TEST_CASE("the IEM format's single OSC angles of p. 863 set one angle each", "[unit]")
{
	HeadOrientation orientation;
	REQUIRE(parse(oscMessage("/SceneRotator/yaw", {floatArg(45.0)}), orientation));
	CHECK(orientation.yaw == Approx(45.0));
	CHECK(orientation.pitch == Approx(0.0));
	CHECK(orientation.roll == Approx(0.0));
	REQUIRE(parse(oscMessage("/SceneRotator/pitch", {floatArg(-15.0)}), orientation));
	CHECK(orientation.yaw == Approx(45.0));
	CHECK(orientation.pitch == Approx(-15.0));
	REQUIRE(parse(oscMessage("/SceneRotator/roll", {floatArg(5.0)}), orientation));
	CHECK(orientation.yaw == Approx(45.0));
	CHECK(orientation.pitch == Approx(-15.0));
	// The manual's roll raises the left side, which is a head tilted to the left.
	CHECK(orientation.roll == Approx(-5.0));
}

TEST_CASE("the IEM and AmbiX OSC quaternions of p. 863 turn the head as their single angles do", "[unit]")
{
	const auto check = [](const HeadOrientation& orientation, double yaw, double pitch, double roll)
	{
		CHECK(orientation.yaw == Approx(yaw).margin(1e-4));
		CHECK(orientation.pitch == Approx(pitch).margin(1e-4));
		CHECK(orientation.roll == Approx(roll).margin(1e-4));
	};
	// Half of a 30 degree turn: cos 15 and sin 15.
	const double angle = 15.0 * 3.14159265358979323846 / 180.0;
	const double c = std::cos(angle);
	const double s = std::sin(angle);
	HeadOrientation orientation;
	// Yaw 30 is (c, 0, 0, s), pitch 30 is (c, 0, s, 0), and roll 30 raises the left side, which is a head tilted to
	// the left. The IEM and AmbiX messages send w, -x, y, z of the scene's turn.
	for (const char* address : {"/SceneRotator/quaternions", "/quaternion"})
	{
		orientation = {};
		REQUIRE(parse(oscMessage("/SceneRotator/yaw", {floatArg(30.0)}), orientation));
		check(orientation, 30.0, 0.0, 0.0);
		REQUIRE(parse(oscMessage(address, {floatArg(c), floatArg(0.0), floatArg(0.0), floatArg(s)}), orientation));
		check(orientation, 30.0, 0.0, 0.0);

		orientation = {};
		REQUIRE(parse(oscMessage("/SceneRotator/pitch", {floatArg(30.0)}), orientation));
		check(orientation, 0.0, 30.0, 0.0);
		REQUIRE(parse(oscMessage(address, {floatArg(c), floatArg(0.0), floatArg(s), floatArg(0.0)}), orientation));
		check(orientation, 0.0, 30.0, 0.0);

		orientation = {};
		REQUIRE(parse(oscMessage("/SceneRotator/roll", {floatArg(30.0)}), orientation));
		check(orientation, 0.0, 0.0, -30.0);
		REQUIRE(parse(oscMessage(address, {floatArg(c), floatArg(s), floatArg(0.0), floatArg(0.0)}), orientation));
		check(orientation, 0.0, 0.0, -30.0);
	}
}

TEST_CASE("the Unity OSC quaternion of p. 863 turns the head with y up and left-handed turns", "[unit]")
{
	const auto check = [](const HeadOrientation& orientation, double yaw, double pitch, double roll)
	{
		CHECK(orientation.yaw == Approx(yaw).margin(1e-4));
		CHECK(orientation.pitch == Approx(pitch).margin(1e-4));
		CHECK(orientation.roll == Approx(roll).margin(1e-4));
	};
	const double angle = 15.0 * 3.14159265358979323846 / 180.0;
	const double c = std::cos(angle);
	const double s = std::sin(angle);
	HeadOrientation orientation;
	// Unity's y points up and its turns are left-handed: the message sends w, -y, z, -x.
	REQUIRE(parse(oscMessage("/quaternions", {floatArg(c), floatArg(0.0), floatArg(s), floatArg(0.0)}), orientation));
	check(orientation, 30.0, 0.0, 0.0);
	REQUIRE(parse(oscMessage("/quaternions", {floatArg(c), floatArg(s), floatArg(0.0), floatArg(0.0)}), orientation));
	check(orientation, 0.0, -30.0, 0.0);
}

TEST_CASE("a head quaternion converts to yaw, pitch and roll", "[unit]")
{
	const double half = std::sqrt(0.5);
	const auto check = [](const HeadOrientation& orientation, double yaw, double pitch, double roll)
	{
		CHECK(orientation.yaw == Approx(yaw).margin(1e-4));
		CHECK(orientation.pitch == Approx(pitch).margin(1e-4));
		CHECK(orientation.roll == Approx(roll).margin(1e-4));
	};
	HeadOrientation orientation;
	REQUIRE(headOrientationFromQuaternion(1.0, 0.0, 0.0, 0.0, orientation));
	check(orientation, 0.0, 0.0, 0.0);
	REQUIRE(headOrientationFromQuaternion(half, 0.0, 0.0, -half, orientation));
	check(orientation, 90.0, 0.0, 0.0);
	REQUIRE(headOrientationFromQuaternion(half, 0.0, -half, 0.0, orientation));
	check(orientation, 0.0, 90.0, 0.0);
	REQUIRE(headOrientationFromQuaternion(half, half, 0.0, 0.0, orientation));
	check(orientation, 0.0, 0.0, 90.0);
	// A quaternion without a direction, or one that is not a number, changes nothing.
	const HeadOrientation kept = orientation;
	CHECK(!headOrientationFromQuaternion(0.0, 0.0, 0.0, 0.0, orientation));
	CHECK(!headOrientationFromQuaternion(std::nan(""), 0.0, 0.0, 0.0, orientation));
	CHECK(orientation == kept);
}

TEST_CASE("damaged and unrelated OSC messages change nothing", "[unit]")
{
	HeadOrientation orientation;
	REQUIRE(parse(oscMessage("/rotation", {floatArg(1.0), floatArg(2.0), floatArg(3.0)}), orientation));
	const HeadOrientation kept = orientation;
	CHECK(!parse(oscMessage("/other", {floatArg(1.0)}), orientation));
	CHECK(!parse({0x2f, 0x68, 0x65, 0x61, 0x64}, orientation));            // cut off
	CHECK(!parse(oscMessage("/head_pose", {floatArg(1.0)}), orientation)); // too few arguments
	std::vector<uint8_t> unknownTag = oscMessage("/head_pose", {floatArg(1.0), floatArg(2.0), floatArg(3.0)});
	const auto comma = std::find(unknownTag.begin(), unknownTag.end(), static_cast<uint8_t>(','));
	REQUIRE(comma != unknownTag.end());
	comma[1] = static_cast<uint8_t>('s'); // ",fff" -> ",sff"
	CHECK(!parse(unknownTag, orientation));
	CHECK(orientation == kept);
}

TEST_CASE("head tracking commands set, reset and recenter the orientation", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json initial = run(client, "headTracking.get");
	CHECK(initial.at("device") == "none");
	CHECK(initial.at("port") == 7000);
	CHECK(initial.at("yaw") == Approx(0.0));
	CHECK(initial.at("pitch") == Approx(0.0));
	CHECK(initial.at("roll") == Approx(0.0));
	CHECK(initial.at("listening") == false);

	std::vector<Json> events;
	{
		const Listener listener(engine,
			[&events](const Event& event)
			{
				if (event.name == "headTracking.changed")
					events.push_back(event.data);
			});
		const Json changed = run(client, "headTracking.set", {{"yaw", 30.0}, {"pitch", 10.0}, {"roll", -5.0}});
		CHECK(changed.at("yaw") == Approx(30.0));
		CHECK(changed.at("pitch") == Approx(10.0));
		CHECK(changed.at("roll") == Approx(-5.0));
		REQUIRE(!events.empty());
		CHECK(events.back().at("yaw") == Approx(30.0));
		const Json reset = run(client, "headTracking.reset");
		CHECK(reset.at("yaw") == Approx(0.0));
		CHECK(reset.at("pitch") == Approx(0.0));
		CHECK(reset.at("roll") == Approx(0.0));
	}
	CHECK(run(client, "headTracking.set", {{"yaw", 40.0}}).at("yaw") == Approx(40.0));
	CHECK(run(client, "headTracking.recenter").at("yaw") == Approx(0.0));

	const Result badPort = client.call("headTracking.set", {{"port", 0}});
	CHECK(!badPort.ok());
	const Result badDevice = client.call("headTracking.set", {{"device", "somewhere"}});
	CHECK(!badDevice.ok());
}

TEST_CASE("the head tracking OSC server receives the orientation", "[integration]")
{
	Engine engine;
	Client client(engine);
	const int port = freeUdpPort();
	REQUIRE(port > 0);
	run(client, "settings.set", {{"values", {{"headTracking.device", "osc"}, {"headTracking.port", port}}}});
	waitFor(client, [](const Json& state) { return state.at("listening") == true; });
	const Json state = run(client, "headTracking.get");
	CHECK(state.at("device") == "osc");
	CHECK(state.at("port") == port);

	// A message sets the orientation, which the query reads.
	REQUIRE(sendUdp(port, oscMessage("/head_pose", {floatArg(10.0), floatArg(90.0), floatArg(-20.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 90.0) < 0.5; });
	const Json received = run(client, "headTracking.get");
	CHECK(received.at("yaw") == Approx(90.0).margin(0.01));
	CHECK(received.at("pitch") == Approx(10.0).margin(0.01));
	CHECK(received.at("roll") == Approx(-20.0).margin(0.01));

	// Recenter makes the current yaw the center: later turns are relative to it.
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(120.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 120.0) < 0.5; });
	CHECK(run(client, "headTracking.recenter").at("yaw") == Approx(0.0).margin(0.01));
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(150.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 30.0) < 0.5; });

	// Reset clears the rotation angles too.
	CHECK(run(client, "headTracking.reset").at("yaw") == Approx(0.0).margin(0.01));
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(180.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 30.0) < 0.5; });

	// The IEM format's single angles work over the socket as well.
	REQUIRE(sendUdp(port, oscMessage("/SceneRotator/pitch", {floatArg(45.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("pitch").get<double>() - 45.0) < 0.5; });

	// Bring the center of the earlier recenter and reset to zero, then wrap outside the range.
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(0.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() + 150.0) < 0.5; });
	CHECK(run(client, "headTracking.reset").at("yaw") == Approx(0.0).margin(0.01));
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(350.0), floatArg(350.0), floatArg(-350.0)})));
	waitFor(client,
		[](const Json& now)
		{
			return std::abs(now.at("yaw").get<double>() + 10.0) < 0.5 &&
				std::abs(now.at("pitch").get<double>() + 10.0) < 0.5 &&
				std::abs(now.at("roll").get<double>() - 10.0) < 0.5;
		});
	const Json wrapped = run(client, "headTracking.get");
	CHECK(wrapped.at("yaw") == Approx(-10.0).margin(0.01));
	CHECK(wrapped.at("pitch") == Approx(-10.0).margin(0.01));
	CHECK(wrapped.at("roll") == Approx(10.0).margin(0.01));

	// A reset near 180 degrees leaves later turns relative to it and wrapped too.
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(175.0), floatArg(175.0), floatArg(-175.0)})));
	waitFor(client,
		[](const Json& now)
		{
			return std::abs(now.at("yaw").get<double>() - 175.0) < 0.5 &&
				std::abs(now.at("pitch").get<double>() - 175.0) < 0.5;
		});
	CHECK(run(client, "headTracking.reset").at("yaw") == Approx(0.0).margin(0.01));
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(-175.0), floatArg(-175.0), floatArg(175.0)})));
	waitFor(client,
		[](const Json& now)
		{
			return std::abs(now.at("yaw").get<double>() - 10.0) < 0.5 &&
				std::abs(now.at("pitch").get<double>() - 10.0) < 0.5 &&
				std::abs(now.at("roll").get<double>() + 10.0) < 0.5;
		});
	const Json recentered = run(client, "headTracking.get");
	CHECK(recentered.at("yaw") == Approx(10.0).margin(0.01));
	CHECK(recentered.at("pitch") == Approx(10.0).margin(0.01));
	CHECK(recentered.at("roll") == Approx(-10.0).margin(0.01));

	// Another device stops listening.
	run(client, "settings.set", {{"key", "headTracking.device"}, {"value", "none"}});
	CHECK(run(client, "headTracking.get").at("listening") == false);
	const Json before = run(client, "headTracking.get");
	REQUIRE(sendUdp(port, oscMessage("/head_pose", {floatArg(50.0), floatArg(50.0), floatArg(50.0)})));
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK(run(client, "headTracking.get") == before);
}

TEST_CASE("the OSC server listens on the port the head tracking setting gives", "[integration]")
{
	Engine engine;
	Client client(engine);
	const int first = freeUdpPort();
	int second = freeUdpPort();
	while (second == first)
		second = freeUdpPort();
	REQUIRE(first > 0);
	REQUIRE(second > 0);
	// The port is the user setting headTracking.port, which headTracking.set writes, and the server opens it.
	const Json set = run(client, "headTracking.set", {{"device", "osc"}, {"port", first}});
	CHECK(set.at("port") == first);
	waitFor(client, [&](const Json& state) { return state.at("port") == first && state.at("listening") == true; });
	CHECK(run(client, "settings.get", {{"key", "headTracking.port"}}).at("value") == first);
	REQUIRE(sendUdp(first, oscMessage("/rotation", {floatArg(0.0), floatArg(60.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 60.0) < 0.5; });

	// Another port moves the server there, and its messages arrive on the new one.
	CHECK(run(client, "headTracking.set", {{"port", second}}).at("port") == second);
	waitFor(client, [&](const Json& state) { return state.at("port") == second && state.at("listening") == true; });
	CHECK(run(client, "settings.get", {{"key", "headTracking.port"}}).at("value") == second);
	REQUIRE(sendUdp(second, oscMessage("/rotation", {floatArg(0.0), floatArg(-40.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() + 40.0) < 0.5; });

	// A port that another program holds is not opened, and the server says so (p. 863).
	int held = freeUdpPort();
	while (held == first || held == second)
		held = freeUdpPort();
	REQUIRE(held > 0);
	startNetwork();
	const Socket socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	REQUIRE(socket != g_badSocket);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(static_cast<uint16_t>(held));
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	REQUIRE(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
	run(client, "headTracking.set", {{"port", held}});
	waitFor(client, [&](const Json& state) { return state.at("port") == held && state.at("listening") == false; });
	closeSocket(socket);
	// The port is free again, and the device is asked for it once more: the server listens on that port now.
	CHECK(run(client, "headTracking.set", {{"port", held}}).at("port") == held);
	waitFor(client, [&](const Json& state) { return state.at("port") == held && state.at("listening") == true; });
}

TEST_CASE("only a set that names the device or the port tries the port again", "[integration]")
{
	Engine engine;
	Client client(engine);
	const int port = freeUdpPort();
	REQUIRE(port > 0);
	startNetwork();
	const Socket socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	REQUIRE(socket != g_badSocket);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(static_cast<uint16_t>(port));
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	REQUIRE(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
	// The device and the port another program holds it on: the server cannot listen there.
	run(client, "headTracking.set", {{"device", "osc"}, {"port", port}});
	waitFor(client, [&](const Json& state) { return state.at("port") == port && state.at("listening") == false; });

	// The port is free now, yet a set that only turns the head leaves the server alone: the Head Tracking
	// window sends one for every step of an angle, and none of them may open a socket.
	closeSocket(socket);
	for (const double yaw : {10.0, 20.0, 30.0})
		CHECK(run(client, "headTracking.set", {{"yaw", yaw}}).at("listening") == false);
	CHECK(run(client, "headTracking.set", {{"pitch", 15.0}, {"roll", 15.0}}).at("listening") == false);

	// The set that names the port asks for it again, and every client hears that the server listens now.
	std::vector<Json> events;
	{
		const Listener listener(engine,
			[&events](const Event& event)
			{
				if (event.name == "headTracking.changed")
					events.push_back(event.data);
			});
		const Json again = run(client, "headTracking.set", {{"port", port}});
		CHECK(again.at("listening") == true);
		REQUIRE(!events.empty());
		CHECK(events.back().at("listening") == true);
		CHECK(events.back().at("port") == port);
	}
	CHECK(run(client, "headTracking.get").at("listening") == true);
}

TEST_CASE("the OSC server announces the orientation it receives", "[integration]")
{
	Engine engine;
	Client client(engine);
	const int port = freeUdpPort();
	REQUIRE(port > 0);
	run(client, "settings.set", {{"values", {{"headTracking.device", "osc"}, {"headTracking.port", port}}}});
	waitFor(client, [](const Json& state) { return state.at("listening") == true; });
	Client watcher(engine);

	const auto announced = [&watcher](double yaw)
	{
		const auto until = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (std::chrono::steady_clock::now() < until)
		{
			const std::optional<Message> message = watcher.wait(std::chrono::milliseconds(20));
			if (!message)
				continue;
			const auto* event = std::get_if<Event>(&*message);
			if (event != nullptr && event->name == "headTracking.changed" &&
				std::abs(event->data.at("yaw").get<double>() - yaw) < 0.5)
				return event->data;
		}
		return Json();
	};

	REQUIRE(sendUdp(port, oscMessage("/head_pose", {floatArg(10.0), floatArg(90.0), floatArg(-20.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 90.0) < 0.5; });
	const Json changed = announced(90.0);
	REQUIRE(changed.is_object());
	CHECK(changed.at("device") == "osc");
	CHECK(changed.at("port") == port);
	CHECK(changed.at("listening") == true);
	CHECK(changed.at("pitch") == Approx(10.0).margin(0.01));
	CHECK(changed.at("roll") == Approx(-20.0).margin(0.01));

	// A burst ends with the last orientation announced once the messages pause.
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(10.0), floatArg(0.0)})));
	REQUIRE(sendUdp(port, oscMessage("/rotation", {floatArg(0.0), floatArg(20.0), floatArg(0.0)})));
	waitFor(client, [](const Json& now) { return std::abs(now.at("yaw").get<double>() - 20.0) < 0.5; });
	CHECK(announced(20.0).is_object());
}
