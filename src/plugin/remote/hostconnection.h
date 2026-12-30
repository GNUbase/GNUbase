// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/connection.h"
#include "platform/process.h"
#include "plugin/remote/protocol.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::plugin::remote
{
	// A host process that cannot be started, or that fails the handshake.
	class LaunchError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	struct LaunchOptions
	{
		std::filesystem::path executable;  // gnubase-pluginhost
		std::string logFile;               // the host's log file name in the log folder
		std::string scanPath;              // non-empty: a scan host for this plugin file, which then exits
		std::filesystem::path errorOutput; // the host's standard error goes there; empty: GNUbase's own
		bool visibleEditors = false;       // false: plugin editors open where no monitor shows them
		// For starting and the handshake. On a busy machine a process can take more than 10 seconds to start; a host
		// that exits first fails at once.
		std::chrono::milliseconds timeout{std::chrono::seconds(30)};
		// The versions sent in the handshake; tests change them to check that hosts refuse other versions.
		uint32_t protocolVersion = g_protocolVersion;
		uint32_t apiVersion = g_apiVersion;
	};

	// The engine's side of one plugin host process: it starts the process, shakes hands over the control connection
	// and runs the process's plugin control thread, which reads replies and notifications and watches the process.
	// Requests may come from any thread except audio threads; they wait for their reply until a timeout. Only the
	// plugin control thread touches the process once it runs, so asking whether the host exited never waits.
	// Destroying it closes the connection, which makes the host exit, and kills a host that doesn't.
	class HostConnection
	{
	public:
		struct Reply
		{
			bool ok = false;
			std::string error; // why it failed: the host's message, a timeout, or the host is gone
			std::vector<uint8_t> body;
			// The request went out but its reply didn't come in time: the host may still carry it out later.
			bool late = false;
		};

		// What a plugin instance asks of the engine. Called on the plugin control thread; must be quick, must not block
		// and must not send requests, whose replies that thread reads.
		using Listener = std::function<void(
			Notification notification, uint32_t detail, uint32_t extra, const std::vector<uint8_t>& payload)>;
		// A question of a plugin instance (isQuestion) and its id for answer(). Called like Listener, so it leaves the
		// answer to another thread.
		using QuestionListener = std::function<void(Message type, uint32_t question, std::vector<uint8_t> body)>;

		// Starts a host process and shakes hands with it. Throws LaunchError. On Linux a host ends when the thread that
		// started it ends (platform::endWithParent), so call it from a thread that lives as long as the host, such as
		// the HostManager's job thread.
		static std::shared_ptr<HostConnection> launch(const LaunchOptions& options);

		~HostConnection();
		HostConnection(const HostConnection&) = delete;
		HostConnection& operator=(const HostConnection&) = delete;
		HostConnection(HostConnection&&) = delete;
		HostConnection& operator=(HostConnection&&) = delete;

		uint32_t processId() const { return m_processId; }
		// Its log file name in the log folder, as launched.
		const std::string& logFile() const { return m_logFile; }

		// [any] The process has exited or crashed, or broke the protocol; it answers no more requests. The plugin
		// control thread looks at the process every 5 ms.
		bool exited() const noexcept { return m_exited.load(std::memory_order_acquire); }
		// [any] One of its plugins missed a deadline: no new plugins go there, and its other plugins fail at their
		// next block instead of waiting for their own deadline.
		bool hung() const noexcept { return m_hung.load(std::memory_order_acquire); }
		void markHung() noexcept { m_hung.store(true, std::memory_order_release); }
		// [any] How long a request that missed its deadline has gone unanswered, with no reply to any request since;
		// zero once the host answers one. A host that is only busy, e.g. with a state transfer, answers within the
		// longest deadline a request has. Its plugins go on processing meanwhile.
		std::chrono::steady_clock::duration silence() const noexcept;

		// Ends the process at once, as a crash would; the plugin control thread kills it. Returns once exited() is
		// true, after a second at most. Never holds a lock meanwhile. Tests use it.
		void kill();

		// A new id for a plugin instance in this host.
		uint32_t newInstance() noexcept { return m_nextInstance.fetch_add(1, std::memory_order_relaxed); }

		// Sends a request and waits for its reply. Not real-time. A request larger than g_maxControlMessage fails at
		// once without reaching the host. With cancel, the wait ends early while *cancel is true, and the reply is
		// dropped when it comes late.
		Reply request(Message type, uint32_t instance, const std::vector<uint8_t>& body,
			std::chrono::milliseconds timeout, const std::atomic<bool>* cancel = nullptr);

		// Sends a request without waiting for its reply, which is dropped when it comes: e.g. to destroy an instance
		// whose Create timed out but may still succeed. False if it could not be sent.
		bool post(Message type, uint32_t instance, const std::vector<uint8_t>& body, std::chrono::milliseconds timeout);

		// [any] Whether the host's main thread may still wait for the answer to that question. It asks one at a time
		// and sends nothing else meanwhile, so any later message of the host says that it has gone on.
		bool waitsFor(uint32_t question) const noexcept
		{
			return m_question.load(std::memory_order_acquire) == question;
		}

		// Answers a question of an instance. False if it could not be sent.
		bool answer(
			uint32_t instance, uint32_t question, const std::vector<uint8_t>& body, std::chrono::milliseconds timeout);

		// [any, not real-time] Sets who gets the notifications and questions of an instance; an empty listener removes
		// both. Once it returns, the previous listeners are not running and are not called again. Must not be called
		// from a listener.
		void listen(uint32_t instance, Listener listener, QuestionListener questions = {});

	private:
		struct Pending
		{
			bool done = false;
			Reply reply;
		};

		HostConnection() = default;
		bool send(Message type, uint32_t instance, uint32_t request, const std::vector<uint8_t>& body,
			std::chrono::steady_clock::time_point deadline, std::string& error);
		void run();
		void received(const ControlMessage& message);
		void finish(); // the process is gone: fails every waiting request

		ipc::Connection m_control;
		uint32_t m_processId = 0;
		std::string m_logFile;
		platform::ChildProcess m_process; // the plugin control thread's while it runs

		std::timed_mutex m_sendMutex; // one sender at a time on the control ring; others wait their own timeout at most
		std::unique_ptr<MessageWriter> m_writer;
		std::mutex m_mutex; // guards everything below
		std::condition_variable m_replied;
		std::map<uint32_t, Pending*> m_pending;
		std::mutex m_dispatchMutex; // held while a listener runs, and by listen()
		std::map<uint32_t, std::pair<Listener, QuestionListener>> m_listeners; // guarded by m_dispatchMutex
		uint32_t m_nextRequest = 1;

		std::atomic<uint32_t> m_nextInstance{1};
		std::atomic<bool> m_exited{false};
		std::atomic<bool> m_hung{false};
		std::atomic<int64_t> m_silentSince{0}; // steady clock ticks when the unanswered request went out; 0: none
		std::atomic<uint32_t> m_question{0};   // the id of the host's last message if it was a question, else 0
		std::atomic<bool> m_killRequested{false};
		std::atomic<bool> m_stopping{false};
		std::thread m_thread; // the plugin control thread
	};
}
