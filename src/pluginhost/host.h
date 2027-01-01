// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/connection.h"
#include "plugin/remote/protocol.h"
#include "plugin/remote/stub.h"
#include "pluginhost/editorframes.h"
#include "pluginhost/formats.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gnubase::pluginhost
{
	// The plugin host process (docs/architecture.md, "Plugin hosting and IPC"). Its main thread runs the control loop:
	// it answers the engine's handshake, creates plugin instances through the format adapters, and passes every
	// main-thread request for an instance to its stub, whose real-time thread processes the instance's blocks. It
	// exits when the engine closes the control connection or its process is gone. A watchdog thread of its own ends
	// the process when the engine is gone even if a plugin blocks the main thread.
	class PluginHost
	{
	public:
		// `control` is the engine's control connection, opened. With `scanPath`, the host is a scan host: it reports
		// that file's plugins on the engine's Scan request and then exits. visibleEditors: see EditorFrames.
		PluginHost(ipc::Connection control, Formats formats, std::string scanPath = {}, bool visibleEditors = false);
		~PluginHost();
		PluginHost(const PluginHost&) = delete;
		PluginHost& operator=(const PluginHost&) = delete;
		PluginHost(PluginHost&&) = delete;
		PluginHost& operator=(PluginHost&&) = delete;

		// Runs until the engine is gone. Returns the exit code: 0 when the engine closed the connection or exited, 3
		// if it broke the protocol, 4 if it speaks another protocol version.
		int run();

	private:
		// Answers the engine's requests that wait and sends what the plugins asked of the engine. Does nothing when
		// called from within itself: a plugin's own message loop runs in a request.
		void serve();
		void handle(const plugin::remote::ControlMessage& message);
		bool create(
			uint32_t instance, plugin::remote::Reader& request, plugin::remote::Writer& reply, std::string& error);
		bool destroy(uint32_t instance, std::string& error);
		bool scan(plugin::remote::Reader& request, plugin::remote::Writer& reply, std::string& error);
		void send(plugin::remote::Message type, const plugin::remote::ControlHeader& header,
			const std::vector<uint8_t>& body);
		bool ask(plugin::remote::Message question, uint32_t instance, const std::vector<uint8_t>& body,
			std::vector<uint8_t>& answer);
		ipc::ReadStatus next(plugin::remote::ControlMessage& message);
		void reply(const plugin::remote::ControlHeader& header, bool ok, const std::string& error,
			const std::vector<uint8_t>& body);
		bool releaseStubs();
		void watchEngine(uint32_t engine);

		ipc::Connection m_control;
		plugin::remote::MessageWriter m_writer;
		plugin::remote::MessageReader m_reader;
		plugin::remote::ControlMessage m_message;
		// Requests that arrived while a plugin waited for an answer of the engine, in order.
		std::deque<plugin::remote::ControlMessage> m_waiting;
		uint32_t m_question = 0; // the id of the last question
		// What is left of g_answerTimeout for questions until the engine's requests that wait are handled.
		std::chrono::steady_clock::duration m_answerTime = plugin::remote::g_answerTimeout;
		bool m_serving = false;
		EditorFrames m_editorFrames; // before the stubs, which own frames, and the plugin files
		Formats m_formats;           // before the stubs: plugin files stay loaded until their instances are gone
		std::string m_scanPath;      // empty: a host for plugins, not a scan
		std::map<uint32_t, std::unique_ptr<plugin::remote::PluginStub>> m_stubs;
		bool m_greeted = false;
		int m_exitCode = -1; // set when the loop should end

		std::mutex m_watchMutex;
		std::condition_variable m_watchWake;
		bool m_watchStop = false;
		std::thread m_watchdog;
	};

	// The plugin host program: parses the command line (--connect <connection> [--log <file name>] [--editors
	// visible|hidden]), opens the connection and runs a PluginHost with the formats. Returns the exit code: 0 the
	// engine is gone, 1 unexpected error, 2 invalid command line, 3 the connection can't be opened or broke, 4 the
	// engine speaks another protocol version.
	int runPluginHost(int argc, char** argv, Formats formats);
}
