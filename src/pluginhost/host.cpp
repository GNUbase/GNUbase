// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/host.h"

#include "platform/log.h"
#include "platform/process.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__) && defined(__i386__)
#include <sys/personality.h>
#endif

namespace gnubase::pluginhost
{
	namespace
	{
		using namespace std::chrono_literals;
		using namespace plugin::remote;

		constexpr auto g_poll = 20ms;
		constexpr auto g_watch = 50ms;
		constexpr auto g_sendTimeout = 10s;
		constexpr auto g_stopTimeout = 2000ms;
	}

	PluginHost::PluginHost(ipc::Connection control, Formats formats, std::string scanPath, bool visibleEditors)
		: m_control(std::move(control)), m_writer(m_control), m_reader(m_control),
		  m_editorFrames(visibleEditors, m_control.peerProcessId(), [this] { serve(); }), m_formats(std::move(formats)),
		  m_scanPath(std::move(scanPath))
	{
		m_watchdog = std::thread([this, engine = m_control.peerProcessId()] { watchEngine(engine); });
	}

	PluginHost::~PluginHost()
	{
		releaseStubs();
		{
			const std::scoped_lock lock(m_watchMutex);
			m_watchStop = true;
		}
		m_watchWake.notify_all();
		m_watchdog.join();
	}

	void PluginHost::watchEngine(uint32_t engine)
	{
		// The main loop notices the engine's end too, but a plugin may block the main thread for good: then only
		// this thread can end the process. Linux has the kernel end it (Connection::open), Windows the engine's job
		// object; macOS has neither.
		const platform::ProcessWatch watch(engine);
		std::unique_lock lock(m_watchMutex);
		while (!m_watchWake.wait_for(lock, g_watch, [this] { return m_watchStop; }))
		{
			if (watch.gone())
			{
				logging::warning("The engine is gone; exiting");
				logging::flush();
				std::_Exit(0);
			}
		}
	}

	int PluginHost::run()
	{
		while (m_exitCode < 0)
		{
			const ipc::WaitResult wait = m_control.waitForControl(m_waiting.empty() ? g_poll : 0ms);
			EditorFrames::pump([this] { serve(); });
			if (m_exitCode >= 0)
				break;

			// The connection reports PeerClosed when the engine closed it and when the engine's process is gone.
			if (wait == ipc::WaitResult::PeerClosed)
			{
				logging::info("The engine closed the connection or is gone");
				m_exitCode = 0;
			}
		}
		if (!releaseStubs())
		{
			// A plugin hangs in process() on its audio thread, which can't be joined: leave without cleaning up.
			logging::error("A plugin hangs; exiting at once");
			logging::flush();
			std::_Exit(m_exitCode);
		}
		return m_exitCode;
	}

	void PluginHost::serve()
	{
		if (m_serving)
			return;
		m_serving = true;
		struct ServingEnd
		{
			bool& serving;
			~ServingEnd() { serving = false; }
		};
		const ServingEnd end{m_serving};
		ipc::ReadStatus status = ipc::ReadStatus::Empty;
		while (m_exitCode < 0 && (status = next(m_message)) == ipc::ReadStatus::Ok)
			handle(m_message);
		if (status == ipc::ReadStatus::Corrupt)
		{
			logging::error("The engine broke the protocol");
			m_exitCode = 3;
		}
		m_answerTime = g_answerTimeout; // no request of the engine waits behind the questions so far
		if (m_exitCode < 0)
		{
			// What the plugins asked of the engine.
			for (auto& [instance, stub] : m_stubs)
			{
				for (const PluginNotification& notification : stub->idle())
				{
					Writer body;
					body.u32(static_cast<uint32_t>(notification.notification));
					body.u32(notification.detail);
					body.u32(notification.extra);
					body.raw(notification.payload.data(), notification.payload.size());
					send(Message::Notify, ControlHeader{0, instance}, body.data());
				}
			}
		}
	}

	bool PluginHost::releaseStubs()
	{
		bool released = true;
		for (auto& [instance, stub] : m_stubs)
		{
			if (!stub->stopAudio(g_stopTimeout))
			{
				// Its plugin runs on in process(): it must not be destroyed. The process ends right after.
				[[maybe_unused]] const PluginStub* const hung = stub.release();
				logging::error("Plugin instance {} hangs", instance);
				released = false;
			}
		}
		m_stubs.clear();
		return released;
	}

	ipc::ReadStatus PluginHost::next(ControlMessage& message)
	{
		if (m_waiting.empty())
			return m_reader.read(message);
		message = std::move(m_waiting.front());
		m_waiting.pop_front();
		return ipc::ReadStatus::Ok;
	}

	bool PluginHost::ask(
		Message question, uint32_t instance, const std::vector<uint8_t>& body, std::vector<uint8_t>& answer)
	{
		// The plugin is in the middle of a call on this thread, so requests that arrive meanwhile wait until it
		// returns. They wait behind all of its questions, which share one time limit.
		const auto asked = std::chrono::steady_clock::now();
		const auto deadline = asked + m_answerTime;
		struct Spent
		{
			std::chrono::steady_clock::duration& left;
			std::chrono::steady_clock::time_point asked;
			~Spent() { left -= std::min(left, std::chrono::steady_clock::now() - asked); }
		};
		const Spent spent{m_answerTime, asked};
		const auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(m_answerTime);
		if (timeout <= 0ms)
			return false; // the last ones have used it up
		if (++m_question == 0)
			++m_question;
		Writer timed;
		timed.u32(static_cast<uint32_t>(timeout.count())); // the engine leaves it out once that is over
		timed.raw(body.data(), body.size());
		if (m_writer.send(question, ControlHeader{m_question, instance}, timed.data(), timeout) != SendResult::Sent)
			return false;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const ipc::WaitResult wait = m_control.waitForControl(g_poll);
			ControlMessage message;
			ipc::ReadStatus status = ipc::ReadStatus::Empty;
			while ((status = m_reader.read(message)) == ipc::ReadStatus::Ok)
			{
				if (message.type != Message::Answer)
				{
					m_waiting.push_back(std::move(message));
					message = ControlMessage();
				}
				else if (message.header.request == m_question && !message.tooLarge)
				{
					answer = std::move(message.body);
					return true;
				}
			}
			if (status == ipc::ReadStatus::Corrupt || wait == ipc::WaitResult::PeerClosed)
				return false; // the main loop ends the process
		}
		return false;
	}

	void PluginHost::send(Message type, const ControlHeader& header, const std::vector<uint8_t>& body)
	{
		if (m_writer.send(type, header, body, g_sendTimeout) != SendResult::Sent)
			logging::warning("Cannot send a message to the engine");
	}

	void PluginHost::reply(
		const ControlHeader& header, bool ok, const std::string& error, const std::vector<uint8_t>& body)
	{
		Writer message;
		message.u8(ok ? 1 : 0);
		message.string(ok ? std::string() : error);
		message.raw(body.data(), ok ? body.size() : 0);
		const SendResult result = m_writer.send(Message::Reply, header, message.data(), g_sendTimeout);
		if (result == SendResult::TooLarge)
		{
			// E.g. a plugin state over the limit: the engine gets an error instead of waiting for nothing.
			logging::error("A reply of {} bytes is too large", message.data().size());
			reply(header, false,
				"the reply is too large: " + std::to_string(message.data().size()) + " bytes, at most " +
					std::to_string(m_writer.maxMessage() - sizeof(ControlHeader)),
				{});
		}
		else if (result != SendResult::Sent)
		{
			logging::warning("Cannot send a reply to the engine");
		}
	}

	void PluginHost::handle(const ControlMessage& message)
	{
		const ControlHeader& header = message.header;
		if (message.type == Message::Answer)
			return; // it came too late: the plugin has given up on it
		if (message.tooLarge)
		{
			reply(header, false, "the request is too large", {});
			return;
		}
		Reader request(message.body);
		Writer body;
		std::string error;
		bool ok = false;
		try
		{
			if (!m_greeted)
			{
				// The handshake comes first: the versions of the messages and of the plugin API.
				const uint32_t protocol = request.u32();
				const uint32_t api = request.u32();
				if (message.type != Message::Hello || !request.ok())
				{
					error = "expected the handshake";
				}
				else if (protocol != g_protocolVersion || api != plugin::g_apiVersion)
				{
					error = "the plugin host speaks protocol " + std::to_string(g_protocolVersion) +
						" and plugin API " + std::to_string(plugin::g_apiVersion) + ", not " +
						std::to_string(protocol) + " and " + std::to_string(api);
				}
				else
				{
					body.u32(g_protocolVersion);
					body.u32(plugin::g_apiVersion);
					body.u32(platform::currentProcessId());
					ok = true;
					m_greeted = true;
				}
				if (!ok)
				{
					logging::error("Refusing the engine: {}", error);
					m_exitCode = 4;
				}
			}
			else if (message.type == Message::Create)
			{
				ok = create(header.instance, request, body, error);
			}
			else if (message.type == Message::Destroy)
			{
				ok = destroy(header.instance, error);
			}
			else if (message.type == Message::Scan)
			{
				ok = scan(request, body, error);
			}
			else if (const auto found = m_stubs.find(header.instance); found != m_stubs.end())
			{
				ok = found->second->handle(message.type, request, body, error);
			}
			else
			{
				error = "no plugin instance " + std::to_string(header.instance);
			}
		}
		catch (const std::exception& exception)
		{
			ok = false;
			error = exception.what();
		}
		reply(header, ok, error, body.data());
	}

	bool PluginHost::scan(Reader& request, Writer& reply, std::string& error)
	{
		const std::string path = request.string();
		if (!request.ok() || path.empty() || path != m_scanPath)
		{
			error = m_scanPath.empty() ? "this host does not scan" : "the scan's file is fixed";
			return false;
		}
		try
		{
			const ScanResult result = m_formats.scan(path);
			writeScanResult(reply, result);
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
			return false;
		}
		m_exitCode = 0; // the engine has its answer: the scan is done
		return true;
	}

	bool PluginHost::create(uint32_t instance, Reader& request, Writer& reply, std::string& error)
	{
		const std::string id = request.string();
		const std::string path = request.string();
		plugin::TrackInfo track;
		const bool hasTrack = request.u8() != 0;
		const bool trackRead = !hasTrack || read(request, track);
		const uint8_t menus = request.u8();
		if (!trackRead || !request.ok() || instance == 0 || m_stubs.count(instance) != 0)
		{
			error = "invalid request";
			return false;
		}
		auto stub = std::make_unique<PluginStub>(m_editorFrames.factory(), m_editorFrames.floatingFactory());
		if (hasTrack)
			stub->setTrackInfo(std::move(track)); // before init(), so the plugin can read it there
		stub->setHostMenus(menus,
			[this, instance](Message question, const std::vector<uint8_t>& body, std::vector<uint8_t>& answer)
			{ return ask(question, instance, body, answer); });
		std::unique_ptr<plugin::Plugin> plugin = m_formats.create(id, path, *stub);
		if (!plugin->init())
		{
			error = "the plugin " + id + " failed to initialize";
			return false;
		}
		write(reply, describe(*plugin, false));
		stub->setPlugin(std::move(plugin));
		m_stubs[instance] = std::move(stub);
		logging::info("Created plugin {} as instance {}", id, instance);
		return true;
	}

	bool PluginHost::destroy(uint32_t instance, std::string& error)
	{
		const auto found = m_stubs.find(instance);
		if (found == m_stubs.end())
			return true; // e.g. one whose Create failed or came after the engine gave up on it
		if (!found->second->stopAudio(g_stopTimeout))
		{
			error = "the plugin hangs in process()";
			return false;
		}
		m_stubs.erase(found);
		logging::info("Destroyed instance {}", instance);
		return true;
	}

	int runPluginHost(int argc, char** argv, Formats formats)
	{
		// This thread loads the plugins. A broken plugin file must fail to load, not wait for somebody to press OK.
		platform::disableErrorDialogs();
#if defined(__linux__) && defined(__i386__)
		// A 32-bit host on a 64-bit kernel: uname, whose machine names the folder of a VST3 bundle's library, then says
		// i686 instead of x86_64.
		personality(PER_LINUX32);
#endif

		try
		{
			std::string connection;
			std::string logFile = "gnubase-pluginhost.log";
			std::string scanPath;
			bool visibleEditors = false;
			// As UTF-8: a scan takes only a request for the file that --scan names, and the engine sends its path in
			// UTF-8.
			const std::vector<std::string> arguments = platform::commandLineArguments(argc, argv);
			for (size_t i = 0; i + 1 < arguments.size(); i += 2)
			{
				const std::string& option = arguments[i];
				const std::string& value = arguments[i + 1];
				if (option == "--connect")
					connection = value;
				else if (option == "--log")
					logFile = value;
				else if (option == "--scan")
					scanPath = value;
				else if (option == "--editors")
					visibleEditors = value == "visible";
			}
			if (connection.empty())
			{
				std::fprintf(stderr,
					"usage: gnubase-pluginhost --connect <connection> [--log <file name>] [--editors "
					"visible|hidden]\n"
					"       gnubase-pluginhost --connect <connection> --scan <plugin file> [--log <file name>]\n");
				return 2;
			}

			const logging::Session logSession(logging::defaultDirectory() / std::filesystem::u8path(logFile));
			ipc::Connection control;
			try
			{
				control = ipc::Connection::open(connection);
			}
			catch (const ipc::Error& error)
			{
				logging::error("{}", std::string_view(error.what()));
				return 3;
			}
			PluginHost host(std::move(control), std::move(formats), std::move(scanPath), visibleEditors);
			return host.run();
		}
		catch (const std::exception& error)
		{
			std::fprintf(stderr, "GNUbase plugin host: %s\n", error.what());
			return 1;
		}
	}
}
