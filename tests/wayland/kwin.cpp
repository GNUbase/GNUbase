// SPDX-License-Identifier: GPL-3.0-or-later
#include "wayland/kwin.h"

#include "testutils/testutils.h"

#include <linux/input-event-codes.h>
#include <wayland-client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace gnubase::test
{
	namespace
	{
		// KWin's protocol org_kde_kwin_fake_input, as far as the tests use it: the requests by their number, in
		// version 4, the first with keys. A request's types only name the interfaces of objects, and it has none.
		enum Request : uint8_t
		{
			Authenticate = 0,
			Button = 2,
			MoveTo = 9,
			Key = 10,
		};
		constexpr int g_version = 4;
		std::array<const wl_interface*, 3> g_noTypes{};
		const std::array<wl_message, 11> g_requests{{{"authenticate", "ss", g_noTypes.data()},
			{"pointer_motion", "ff", g_noTypes.data()}, {"button", "uu", g_noTypes.data()},
			{"axis", "uf", g_noTypes.data()}, {"touch_down", "2uff", g_noTypes.data()},
			{"touch_motion", "2uff", g_noTypes.data()}, {"touch_up", "2u", g_noTypes.data()},
			{"touch_cancel", "2", g_noTypes.data()}, {"touch_frame", "2", g_noTypes.data()},
			{"pointer_motion_absolute", "3ff", g_noTypes.data()}, {"keyboard_key", "4uu", g_noTypes.data()}}};
		const wl_interface g_fakeInput{
			"org_kde_kwin_fake_input", g_version, static_cast<int>(g_requests.size()), g_requests.data(), 0, nullptr};

		// KWin's window rules: 2 matches a part of the title, and as a rule forces the value.
		void writeRules(const std::vector<Kwin::Placed>& windows)
		{
			const char* folder = std::getenv("XDG_CONFIG_HOME");
			if (folder == nullptr)
				throw std::runtime_error("KWin needs a folder for its settings");
			std::ofstream rules(std::filesystem::path(folder) / "kwinrulesrc");
			std::string names;
			for (size_t i = 1; i <= windows.size(); ++i)
			{
				const Kwin::Placed& window = windows[i - 1];
				rules << "[" << i << "]\ntitle=" << window.title << "\ntitlematch=2\nposition=" << window.x << ","
					  << window.y << "\npositionrule=2\nnoborder=true\nnoborderrule=2\n";
				names += (names.empty() ? "" : ",") + std::to_string(i);
			}
			rules << "[General]\ncount=" << windows.size() << "\nrules=" << names << "\n";
		}
	}

	struct Kwin::Input
	{
		Input() = default;
		~Input()
		{
			if (fake != nullptr)
				wl_proxy_destroy(fake);
			if (display != nullptr)
				wl_display_disconnect(display);
		}
		Input(const Input&) = delete;
		Input& operator=(const Input&) = delete;
		Input(Input&&) = delete;
		Input& operator=(Input&&) = delete;

		bool connect()
		{
			display = wl_display_connect(g_socket);
			if (display == nullptr)
				return false;
			static constexpr wl_registry_listener listener{
				[](void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
				{
					if (std::strcmp(interface, g_fakeInput.name) == 0 && version >= g_version)
						static_cast<Input*>(data)->fake =
							static_cast<wl_proxy*>(wl_registry_bind(registry, name, &g_fakeInput, g_version));
				},
				[](void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {}};
			wl_registry* registry = wl_display_get_registry(display);
			wl_registry_add_listener(registry, &listener, this);
			settle(display);
			wl_registry_destroy(registry);
			if (fake == nullptr)
				throw std::runtime_error("KWin takes no made-up input");
			send(Authenticate, "gnubase-tests", "drags between windows");
			return true;
		}

		template <typename First, typename Second> void send(Request request, First first, Second second) const
		{
			wl_proxy_marshal(fake, request, first, second);
			settle(display);
		}

		wl_display* display = nullptr;
		wl_proxy* fake = nullptr;
	};

	std::filesystem::path Kwin::program()
	{
		const char* path = std::getenv("PATH");
		std::istringstream folders(path != nullptr ? path : "");
		std::error_code error;
		for (std::string folder; std::getline(folders, folder, ':');)
			if (const std::filesystem::path file = std::filesystem::path(folder) / "kwin_wayland";
				std::filesystem::exists(file, error))
				return file;
		return {};
	}

	Kwin::Kwin(int width, int height, const std::vector<Placed>& windows) : m_input(std::make_unique<Input>())
	{
		writeRules(windows);
		const std::filesystem::path log = outputDirectory() / "kwin.log";
		std::filesystem::remove(log);
		m_process = platform::ChildProcess::start(program(),
			{"--virtual", "--width", std::to_string(width), "--height", std::to_string(height), "--socket", g_socket,
				"--no-lockscreen", "--no-global-shortcuts", "--no-kactivities"},
			log);
		const auto end = std::chrono::steady_clock::now() + g_waitTimeout;
		while (!m_input->connect())
		{
			if (!m_process.running() || std::chrono::steady_clock::now() > end)
				throw std::runtime_error("KWin doesn't start: " + readText(log));
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}

	Kwin::~Kwin() = default;

	void Kwin::move(double x, double y)
	{
		m_input->send(MoveTo, wl_fixed_from_double(x), wl_fixed_from_double(y));
	}

	void Kwin::press()
	{
		m_input->send(Button, uint32_t{BTN_LEFT}, uint32_t{1});
	}

	void Kwin::release()
	{
		m_input->send(Button, uint32_t{BTN_LEFT}, uint32_t{0});
	}

	void Kwin::escape()
	{
		m_input->send(Key, uint32_t{KEY_ESC}, uint32_t{1});
		m_input->send(Key, uint32_t{KEY_ESC}, uint32_t{0});
	}

	void Kwin::settle(wl_display* connection)
	{
		if (wl_display_roundtrip(connection) < 0)
			throw std::runtime_error("KWin closed the connection");
	}
}
