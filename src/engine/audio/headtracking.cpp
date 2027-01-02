// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/headtracking.h"

#include "engine/engine.h"
#include "engine/settings/usersettings.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		// How often the receiver thread announces an orientation it received, with the last one following a pause.
		constexpr std::chrono::milliseconds g_announceInterval{50};

#ifdef _WIN32
		using Socket = SOCKET;
		constexpr Socket g_invalidSocket = INVALID_SOCKET;
#else
		using Socket = int;
		constexpr Socket g_invalidSocket = -1;
#endif

		void closeSocket(Socket socket)
		{
#ifdef _WIN32
			closesocket(socket);
#else
			::close(socket);
#endif
		}

		// The degrees wrapped to [-180, 180).
		double normalizeAngle(double degrees) noexcept
		{
			const double turned = std::fmod(degrees + 180.0, 360.0);
			return (turned < 0.0 ? turned + 360.0 : turned) - 180.0;
		}

		bool readOscString(const uint8_t* data, size_t size, size_t& offset, std::string_view& text) noexcept
		{
			size_t end = offset;
			while (end < size && data[end] != 0)
				++end;
			if (end >= size)
				return false;
			text = std::string_view(reinterpret_cast<const char*>(data + offset), end - offset);
			const size_t next = (end + 4) & ~size_t{3};
			if (next > size)
				return false;
			offset = next;
			return true;
		}

		bool readFloat(const uint8_t* data, size_t size, size_t& offset, double& value) noexcept
		{
			if (offset > size || size - offset < 4)
				return false;
			const uint32_t bits = (static_cast<uint32_t>(data[offset]) << 24) |
				(static_cast<uint32_t>(data[offset + 1]) << 16) | (static_cast<uint32_t>(data[offset + 2]) << 8) |
				static_cast<uint32_t>(data[offset + 3]);
			float number = 0.0f;
			std::memcpy(&number, &bits, sizeof(number));
			if (!std::isfinite(number))
				return false;
			value = static_cast<double>(number);
			offset += 4;
			return true;
		}

		bool readInt(size_t size, size_t& offset) noexcept
		{
			if (offset > size || size - offset < 4)
				return false;
			offset += 4;
			return true;
		}

		bool readFloats(const uint8_t* data, size_t size, size_t& offset, double* values, size_t count) noexcept
		{
			for (size_t i = 0; i < count; ++i)
				if (!readFloat(data, size, offset, values[i]))
					return false;
			return true;
		}
	}

	bool operator==(const HeadOrientation& a, const HeadOrientation& b)
	{
		return a.yaw == b.yaw && a.pitch == b.pitch && a.roll == b.roll;
	}

	bool operator!=(const HeadOrientation& a, const HeadOrientation& b)
	{
		return !(a == b);
	}

	bool headOrientationFromQuaternion(double w, double x, double y, double z, HeadOrientation& orientation) noexcept
	{
		if (!std::isfinite(w) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
			return false;
		const double length = std::sqrt((w * w) + (x * x) + (y * y) + (z * z));
		if (!(length > 1e-12))
			return false;
		w /= length;
		x = -x / length;
		y = -y / length;
		z = -z / length;
		// The rotation matrix of the inverse quaternion, in Ambisonics' axes (x front, y left, z up).
		const double a00 = 1.0 - (2.0 * ((y * y) + (z * z)));
		const double a01 = 2.0 * ((x * y) - (w * z));
		const double a02 = 2.0 * ((x * z) + (w * y));
		const double a10 = 2.0 * ((x * y) + (w * z));
		const double a11 = 1.0 - (2.0 * ((x * x) + (z * z)));
		const double a12 = 2.0 * ((y * z) - (w * x));
		const double a22 = 1.0 - (2.0 * ((x * x) + (y * y)));
		// In the room's axes (x right, y front, z up), the listener's head turns the room's directions by this.
		const double toDegrees = 180.0 / g_pi;
		const double sp = std::clamp(a02, -1.0, 1.0);
		orientation.pitch = std::asin(sp) * toDegrees;
		if (std::sqrt((a00 * a00) + (a01 * a01)) > 1e-9)
		{
			orientation.yaw = std::atan2(-a01, a00) * toDegrees;
			orientation.roll = std::atan2(a12, a22) * toDegrees;
		}
		else
		{
			// Looking straight up or down: yaw and roll turn about the same axis; the roll takes it all.
			orientation.yaw = 0.0;
			orientation.roll = std::atan2(sp >= 0.0 ? -a10 : a10, a11) * toDegrees;
		}
		return true;
	}

	bool parseHeadTrackingOsc(const uint8_t* data, size_t size, HeadOrientation& orientation) noexcept
	{
		if (data == nullptr)
			return false;
		size_t offset = 0;
		std::string_view address;
		if (!readOscString(data, size, offset, address))
			return false;
		std::string_view tags;
		if (!readOscString(data, size, offset, tags))
			return false;
		const auto quaternion = [&](double w, double x, double y, double z) noexcept
		{
			HeadOrientation turned;
			if (!headOrientationFromQuaternion(w, x, y, z, turned))
				return false;
			orientation = turned;
			return true;
		};
		if (address == "/head_pose")
		{
			if (tags == ",fff")
			{
				double values[3]{};
				if (!readFloats(data, size, offset, values, 3))
					return false;
				orientation.pitch = values[0];
				orientation.yaw = values[1];
				orientation.roll = values[2];
				return true;
			}
			if (tags == ",iffffff")
			{
				if (!readInt(size, offset))
					return false;
				double values[6]{};
				if (!readFloats(data, size, offset, values, 6))
					return false;
				orientation.pitch = values[3];
				orientation.yaw = values[4];
				orientation.roll = values[5];
				return true;
			}
			return false;
		}
		if (address == "/rotation")
		{
			if (tags != ",fff")
				return false;
			double values[3]{};
			if (!readFloats(data, size, offset, values, 3))
				return false;
			orientation.pitch = values[0];
			orientation.yaw = values[1];
			orientation.roll = values[2];
			return true;
		}
		if (address == "/SceneRotator/yaw" || address == "/SceneRotator/pitch" || address == "/SceneRotator/roll")
		{
			if (tags != ",f")
				return false;
			double value = 0.0;
			if (!readFloat(data, size, offset, value))
				return false;
			if (address == "/SceneRotator/yaw")
				orientation.yaw = value;
			else if (address == "/SceneRotator/pitch")
				orientation.pitch = value;
			else
				orientation.roll = -value;
			return true;
		}
		if (address == "/SceneRotator/quaternions" || address == "/quaternion" || address == "/quaternions")
		{
			if (tags != ",ffff")
				return false;
			double values[4]{};
			if (!readFloats(data, size, offset, values, 4))
				return false;
			// The IEM and AmbiX messages send w, -x, y, z; Unity sends w, -y, z, -x, in axes with x to the
			// front, y to the right and z down.
			if (address == "/quaternion" || address == "/SceneRotator/quaternions")
				return quaternion(values[0], -values[1], -values[2], -values[3]);
			return quaternion(values[0], -values[3], values[1], -values[2]);
		}
		return false;
	}

	struct HeadTracking::Impl
	{
		explicit Impl(const settings::Store& userSettings) : settings(userSettings) {}

		~Impl() { stopListener(); }

		void startListener()
		{
			pending = false;
			lastAnnounce = {};
#ifdef _WIN32
			if (!winsock)
			{
				WSADATA data{};
				if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
				{
					logging::warning("Head tracking: the OSC server could not start Winsock");
					return;
				}
				winsock = true;
			}
#endif
			socket = ::socket(AF_INET, SOCK_DGRAM, 0);
			if (socket == g_invalidSocket)
			{
				logging::warning("Head tracking: the OSC server could not open a UDP socket");
				stopNetwork();
				return;
			}
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_port = htons(static_cast<uint16_t>(port));
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
			{
				logging::warning("Head tracking: the OSC server could not listen on UDP port {}", port);
				closeSocket(socket);
				socket = g_invalidSocket;
				stopNetwork();
				return;
			}
			running.store(true, std::memory_order_release);
			listening.store(true, std::memory_order_release);
			receiver = std::thread([this] { receive(); });
		}

		void stopListener()
		{
			running.store(false, std::memory_order_release);
			if (receiver.joinable())
				receiver.join();
			if (socket != g_invalidSocket)
			{
				closeSocket(socket);
				socket = g_invalidSocket;
			}
			listening.store(false, std::memory_order_release);
			stopNetwork();
		}

		void stopNetwork()
		{
#ifdef _WIN32
			if (winsock)
			{
				WSACleanup();
				winsock = false;
			}
#endif
		}

		void receive()
		{
			std::array<uint8_t, 2048> buffer{};
			while (running.load(std::memory_order_relaxed))
			{
				fd_set readable;
				FD_ZERO(&readable);
				FD_SET(socket, &readable);
				timeval timeout{};
				timeout.tv_usec = 50000;
#ifdef _WIN32
				const int ready = ::select(0, &readable, nullptr, nullptr, &timeout);
#else
				const int ready = ::select(socket + 1, &readable, nullptr, nullptr, &timeout);
#endif
				if (ready <= 0)
				{
					announce();
					continue;
				}
				sockaddr_in from{};
#ifdef _WIN32
				int fromLength = sizeof(from);
#else
				socklen_t fromLength = sizeof(from);
#endif
				const auto received = ::recvfrom(socket, reinterpret_cast<char*>(buffer.data()),
					static_cast<int>(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
				if (received <= 0)
					continue;
				handle(buffer.data(), static_cast<size_t>(received));
			}
		}

		void handle(const uint8_t* data, size_t size)
		{
			HeadOrientation raw{rawYaw.load(std::memory_order_relaxed), rawPitch.load(std::memory_order_relaxed),
				rawRoll.load(std::memory_order_relaxed)};
			if (!parseHeadTrackingOsc(data, size, raw))
				return;
			const double nextYaw = normalizeAngle(raw.yaw - centerYaw.load(std::memory_order_relaxed));
			const double nextPitch = normalizeAngle(raw.pitch - centerPitch.load(std::memory_order_relaxed));
			const double nextRoll = normalizeAngle(raw.roll - centerRoll.load(std::memory_order_relaxed));
			const bool changed = nextYaw != yaw.load(std::memory_order_relaxed) ||
				nextPitch != pitch.load(std::memory_order_relaxed) || nextRoll != roll.load(std::memory_order_relaxed);
			rawYaw.store(raw.yaw, std::memory_order_relaxed);
			rawPitch.store(raw.pitch, std::memory_order_relaxed);
			rawRoll.store(raw.roll, std::memory_order_relaxed);
			yaw.store(nextYaw, std::memory_order_relaxed);
			pitch.store(nextPitch, std::memory_order_relaxed);
			roll.store(nextRoll, std::memory_order_relaxed);
			if (changed)
				pending = true;
			announce();
		}

		// Announces the received orientation at most every g_announceInterval and the last one once the messages
		// pause. Only the receiver thread calls it.
		void announce()
		{
			if (!pending || engine == nullptr)
				return;
			const auto now = std::chrono::steady_clock::now();
			if (lastAnnounce.time_since_epoch().count() != 0 && now - lastAnnounce < g_announceInterval)
				return;
			lastAnnounce = now;
			pending = false;
			engine->broadcast("headTracking.changed", status());
		}

		void reset() noexcept
		{
			centerYaw.store(rawYaw.load(std::memory_order_relaxed), std::memory_order_relaxed);
			centerPitch.store(rawPitch.load(std::memory_order_relaxed), std::memory_order_relaxed);
			centerRoll.store(rawRoll.load(std::memory_order_relaxed), std::memory_order_relaxed);
			yaw.store(0.0, std::memory_order_relaxed);
			pitch.store(0.0, std::memory_order_relaxed);
			roll.store(0.0, std::memory_order_relaxed);
		}

		void recenter() noexcept
		{
			centerYaw.store(rawYaw.load(std::memory_order_relaxed), std::memory_order_relaxed);
			yaw.store(0.0, std::memory_order_relaxed);
		}

		Json status() const
		{
			return {{"device", device}, {"port", port}, {"yaw", yaw.load(std::memory_order_relaxed)},
				{"pitch", pitch.load(std::memory_order_relaxed)}, {"roll", roll.load(std::memory_order_relaxed)},
				{"listening", listening.load(std::memory_order_relaxed)}};
		}

		const settings::Store& settings;
		Engine* engine = nullptr;
		std::string device = "none";
		int port = 7000;
		Socket socket = g_invalidSocket;
#ifdef _WIN32
		bool winsock = false;
#endif
		std::thread receiver;
		std::atomic<bool> running{false};
		std::atomic<bool> listening{false};
		std::atomic<double> yaw{0.0};
		std::atomic<double> pitch{0.0};
		std::atomic<double> roll{0.0};
		std::atomic<double> rawYaw{0.0};
		std::atomic<double> rawPitch{0.0};
		std::atomic<double> rawRoll{0.0};
		std::atomic<double> centerYaw{0.0};
		std::atomic<double> centerPitch{0.0};
		std::atomic<double> centerRoll{0.0};
		bool pending = false; // the receiver thread has an orientation that hasn't been announced
		std::chrono::steady_clock::time_point lastAnnounce;
	};

	HeadTracking::HeadTracking(const settings::Store& settings) : m_impl(std::make_unique<Impl>(settings))
	{
	}

	HeadTracking::~HeadTracking() = default;

	HeadOrientation HeadTracking::orientation() const noexcept
	{
		return {m_impl->yaw.load(std::memory_order_relaxed), m_impl->pitch.load(std::memory_order_relaxed),
			m_impl->roll.load(std::memory_order_relaxed)};
	}

	void HeadTracking::apply(CommandContext* context)
	{
		const std::string nextDevice = m_impl->settings.get(settings::g_headTrackingDevice);
		const int nextPort =
			static_cast<int>(std::clamp<int64_t>(m_impl->settings.get(settings::g_headTrackingPort), 1, 65535));
		if (nextDevice == m_impl->device && nextPort == m_impl->port)
			return;
		m_impl->stopListener();
		m_impl->device = nextDevice;
		m_impl->port = nextPort;
		if (m_impl->device == "osc")
			m_impl->startListener();
		if (context != nullptr)
			context->emit("headTracking.changed", m_impl->status());
	}

	void HeadTracking::registerCommands(Engine& engine)
	{
		m_impl->engine = &engine;
		const Json number = {{"type", "number"}, {"minimum", -180.0}, {"maximum", 180.0}};
		const Json device = {{"type", "string"}, {"enum", {"none", "osc"}}};
		const Json port = {{"type", "integer"}, {"minimum", 1}, {"maximum", 65535}};
		const Json state = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"device", device}, {"port", port}, {"yaw", number}, {"pitch", number}, {"roll", number},
					{"listening", {{"type", "boolean"}}}}},
			{"required", {"device", "port", "yaw", "pitch", "roll", "listening"}}};
		engine.registerCommand(
			{"headTracking.get", 1,
				"The head tracking state (reference manual pp. 862-866): the tracking device (device: "
				"none or osc for an OSC server), port (the UDP port of the OSC server, on 127.0.0.1), "
				"the head's orientation in degrees (yaw to the right, pitch up and roll towards the "
				"right shoulder), and listening (whether the OSC server is open). The orientation is "
				"what the Ambisonics decoder turns the sound field by while its decoderHeadTracking is "
				"on, and where its Follow Head sector points; an OSC message or headTracking.set "
				"changes it, and an orientation the OSC server receives is announced as "
				"headTracking.changed at most every 50 ms.",
				CommandInfo{}.parameters, state, true},
			[this](CommandContext&) { return m_impl->status(); });
		engine.registerCommand(
			{"headTracking.set", 1,
				"Sets the head tracking's device (none or osc, saved as the user setting "
				"headTracking.device), its OSC server's port (headTracking.port), and its orientation "
				"yaw, pitch and roll in degrees, each only when given. The orientation stays until the "
				"next OSC message or command; headTracking.reset and headTracking.recenter clear the "
				"angles as the Head Tracking window's buttons do. A call that names the device or the "
				"port asks the OSC server for its port once more, which another program may have held "
				"before, and a call that names neither leaves it alone. Returns the state "
				"headTracking.get gives and announces headTracking.changed.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"device", device}, {"port", port}, {"yaw", number}, {"pitch", number}, {"roll", number}}}},
				state, false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				// The same port the server could not open, asked for again once it is free: nothing changes for
				// apply(), which leaves a listener alone whose device and port stay, so a set that names the device or
				// the port tries it once more below. A set that only turns the head leaves the port alone, so the
				// window's every step of an angle doesn't open a socket on this thread, nor say again that another
				// program holds it.
				const bool names = parameters.contains("device") || parameters.contains("port");
				const std::string device =
					parameters.contains("device") ? parameters.at("device").get<std::string>() : m_impl->device;
				const bool again = names && device == "osc" && m_impl->device == "osc" &&
					(!parameters.contains("port") ||
						static_cast<int>(std::clamp<int64_t>(parameters.at("port").get<int64_t>(), 1, 65535)) ==
							m_impl->port) &&
					!m_impl->listening.load(std::memory_order_acquire);
				Json values = Json::object();
				if (parameters.contains("device"))
					values["headTracking.device"] = parameters.at("device");
				if (parameters.contains("port"))
					values["headTracking.port"] = parameters.at("port");
				if (!values.empty())
					m_impl->engine->setSettings(context, values);
				bool reopened = false;
				if (again && !m_impl->listening.load(std::memory_order_acquire))
				{
					m_impl->startListener();
					reopened = m_impl->listening.load(std::memory_order_acquire);
				}
				bool moved = false;
				if (parameters.contains("yaw"))
				{
					m_impl->yaw.store(parameters.at("yaw").get<double>(), std::memory_order_relaxed);
					moved = true;
				}
				if (parameters.contains("pitch"))
				{
					m_impl->pitch.store(parameters.at("pitch").get<double>(), std::memory_order_relaxed);
					moved = true;
				}
				if (parameters.contains("roll"))
				{
					m_impl->roll.store(parameters.at("roll").get<double>(), std::memory_order_relaxed);
					moved = true;
				}
				// A port that opens now is news for every client, which reads listening in the state they see.
				if (moved || reopened)
					context.emit("headTracking.changed", m_impl->status());
				return m_impl->status();
			});
		engine.registerCommand({"headTracking.reset", 1,
								   "Resets the head tracking's rotation angles to zero, as the Head Tracking window's "
								   "Reset button does (reference manual p. 862). With the OSC server running, the "
								   "current orientation becomes the new zero. Returns headTracking.get's state and "
								   "announces headTracking.changed.",
								   CommandInfo{}.parameters, state, false},
			[this](CommandContext& context)
			{
				m_impl->reset();
				context.emit("headTracking.changed", m_impl->status());
				return m_impl->status();
			});
		engine.registerCommand(
			{"headTracking.recenter", 1,
				"Defines the current yaw rotation angle as the center, as the Head Tracking window's "
				"Recenter button does (reference manual p. 862): the yaw becomes zero and later turns "
				"are relative to it, while pitch and roll stay. Returns headTracking.get's state and "
				"announces headTracking.changed.",
				CommandInfo{}.parameters, state, false},
			[this](CommandContext& context)
			{
				m_impl->recenter();
				context.emit("headTracking.changed", m_impl->status());
				return m_impl->status();
			});
	}
}
