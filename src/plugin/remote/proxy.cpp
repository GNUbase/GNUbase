// SPDX-License-Identifier: GPL-3.0-or-later
#include "plugin/remote/proxy.h"

#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "platform/text.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <thread>

namespace gnubase::plugin::remote
{
	namespace
	{
		constexpr auto g_version = g_messageVersion;
		// The audio thread waits for an answer in slices this long, so a host that crashed or was marked hung
		// meanwhile fails the block at once instead of at its deadline.
		constexpr std::chrono::nanoseconds g_slice = std::chrono::milliseconds(1);

		std::vector<uint32_t> channelsPerPort(const std::vector<AudioPortInfo>& ports)
		{
			std::vector<uint32_t> channels;
			channels.reserve(ports.size());
			for (const AudioPortInfo& port : ports)
				channels.push_back(port.channelCount);
			return channels;
		}

		void silence(const Process& process) noexcept
		{
			for (uint32_t port = 0; port < process.audioOutputCount; ++port)
			{
				AudioBuffer& buffer = process.audioOutputs[port];
				for (uint32_t c = 0; c < buffer.channelCount; ++c)
					std::fill(buffer.channels[c], buffer.channels[c] + process.frames, 0.0f);
				buffer.constantMask = ~uint64_t{0};
			}
		}

		bool isCoreEvent(const Event& event)
		{
			return event.space == g_coreEventSpace;
		}

		bool isPerNote(const Event& event)
		{
			return event.noteId != -1 || event.key != -1;
		}

		bool sameParams(const std::vector<ParamInfo>& a, const std::vector<ParamInfo>& b)
		{
			return std::equal(a.begin(), a.end(), b.begin(), b.end(),
				[](const ParamInfo& x, const ParamInfo& y) { return x.id == y.id; });
		}

		// The parameter values a block or a flush has room for: the host's event list keeps the rest for ends.
		constexpr size_t g_maxValues = g_maxEvents - (g_maxEvents / 8);

		// The most questions a proxy keeps until refresh(). A host's main thread asks one at a time; while the plugin
		// moves there are two hosts.
		constexpr size_t g_maxQuestions = 4;
	}

	std::chrono::nanoseconds Deadlines::forBlock(uint32_t frames, double sampleRate, bool offlineBlock) const noexcept
	{
		if (offlineBlock)
			return offline;
		if (sampleRate <= 0.0)
			return realtimeMaximum;
		const std::chrono::duration<double> period(static_cast<double>(frames) / sampleRate * realtimeBlocks);
		const auto deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(period);
		return std::max(realtimeMinimum, std::min(deadline, realtimeMaximum));
	}

	const char* toString(Failure failure)
	{
		switch (failure)
		{
		case Failure::None:
			return "none";
		case Failure::Deadline:
			return "deadline";
		case Failure::HostGone:
			return "host gone";
		case Failure::Protocol:
			return "protocol";
		}
		return "unknown";
	}

	RemotePlugin::RemotePlugin(
		std::string id, std::string path, std::shared_ptr<HostConnection> host, Deadlines deadlines, Host* engineHost)
		: m_id(std::move(id)), m_path(std::move(path)), m_deadlines(deadlines), m_host(engineHost),
		  m_binding(std::make_shared<Binding>()), m_message(g_maxAudioMessage)
	{
		m_binding->host = std::move(host);
		m_descriptor.id = m_id;
		if (m_host != nullptr)
		{
			m_hostParams = plugin::extension<HostParams>(*m_host);
			m_hostAudioPorts = plugin::extension<HostAudioPorts>(*m_host);
			m_hostNotePorts = plugin::extension<HostNotePorts>(*m_host);
			m_hostNoteNames = plugin::extension<HostNoteNames>(*m_host);
			m_hostState = plugin::extension<HostState>(*m_host);
			m_hostLatency = plugin::extension<HostLatency>(*m_host);
			m_hostTail = plugin::extension<HostTail>(*m_host);
			m_hostVoices = plugin::extension<HostVoices>(*m_host);
			m_hostTrackInfo = plugin::extension<HostTrackInfo>(*m_host);
			m_hostGui = plugin::extension<HostGui>(*m_host);
			m_hostContextMenu = plugin::extension<HostContextMenu>(*m_host);
			m_hostMenuPopup = plugin::extension<HostMenuPopup>(*m_host);
			m_hostPlayback = plugin::extension<HostPlayback>(*m_host);
		}
	}

	RemotePlugin::~RemotePlugin()
	{
		try
		{
			if (m_onDestroy)
				m_onDestroy();
		}
		catch (...) // NOLINT(bugprone-empty-catch): a destructor can't report it; only out of memory gets here
		{
			// The manager's entry is left behind.
		}
		const std::scoped_lock calls(m_callMutex);
		publish(nullptr);
		try
		{
			release(*binding(), failure() != Failure::None);
		}
		catch (...) // NOLINT(bugprone-empty-catch): a destructor can't report it; only out of memory gets here
		{
			// The host process destroys the instance when it ends.
		}
	}

	std::shared_ptr<RemotePlugin::Binding> RemotePlugin::binding() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_binding;
	}

	std::shared_ptr<HostConnection> RemotePlugin::host() const
	{
		return binding()->host;
	}

	HostConnection::Reply RemotePlugin::call(
		Binding& binding, Message type, const std::vector<uint8_t>& body, std::chrono::milliseconds timeout)
	{
		if (!binding.host)
			return {false, "no plugin host", {}, false};
		HostConnection::Reply reply = binding.host->request(type, binding.instance, body, timeout);
		binding.unanswered = reply.late;
		return reply;
	}

	bool RemotePlugin::create(Binding& binding, PluginInfo& info, std::string& error)
	{
		if (!binding.host)
		{
			error = "no plugin host";
			return false;
		}
		binding.instance = binding.host->newInstance();
		// The listener keeps no reference to the connection, which owns it.
		binding.host->listen(
			binding.instance,
			[this](Notification notification, uint32_t detail, uint32_t extra, const std::vector<uint8_t>& payload)
			{ notified(notification, detail, extra, payload); },
			[this, host = std::weak_ptr<HostConnection>(binding.host), instance = binding.instance](
				Message type, uint32_t id, std::vector<uint8_t> body)
			{ asked({host, instance, type, id, std::move(body), std::chrono::steady_clock::now(), {}}); });
		Writer writer;
		writer.string(m_id);
		writer.string(m_path);
		// The track info goes with it, so the plugin can read it from HostTrackInfo in its init().
		TrackInfo track;
		const bool hasTrack = trackInfo(track);
		writer.u8(hasTrack ? 1 : 0);
		if (hasTrack)
			write(writer, track);
		writer.u8(static_cast<uint8_t>((m_hostContextMenu != nullptr ? OffersContextMenu : 0) |
			(m_hostMenuPopup != nullptr ? OffersMenuPopup : 0)));
		const HostConnection::Reply reply = call(binding, Message::Create, writer.data(), m_deadlines.job);
		if (!reply.ok)
		{
			// A Create that the host carries out after the engine gave up on it would leave an orphan behind.
			if (reply.late)
				binding.host->post(Message::Destroy, binding.instance, {}, m_deadlines.query);
			binding.host->listen(binding.instance, {});
			error = reply.error;
			return false;
		}
		binding.created = true;
		Reader reader(reply.body);
		if (!read(reader, info))
		{
			release(binding, false); // or another init() would take it for an initialized plugin
			error = "the plugin host sent invalid plugin info";
			return false;
		}
		if (!m_audioSources.empty() && !openIn(binding, error))
		{
			release(binding, false);
			return false;
		}
		if (m_musicalContent && !sendMusicalContent(binding, *m_musicalContent, error))
		{
			release(binding, false);
			return false;
		}
		return true;
	}

	bool RemotePlugin::sendMusicalContent(Binding& binding, const MusicalContent& content, std::string& error) const
	{
		Writer writer;
		write(writer, content);
		const HostConnection::Reply reply = call(binding, Message::SetMusicalContent, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (reply.ok && reader.u8() != 0 && reader.ok())
			return true;
		error = "the plugin cannot take the musical context: " + (reply.ok ? std::string("refused") : reply.error);
		return false;
	}

	bool RemotePlugin::openIn(Binding& binding, std::string& error) const
	{
		Writer writer;
		writer.u8(m_editsAudio ? 1 : 0);
		write(writer, m_audioSources);
		const HostConnection::Reply reply = call(binding, Message::OpenAudioSources, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (reply.ok && reader.u8() != 0 && reader.ok())
			return true;
		error = "the plugin cannot open the audio: " + (reply.ok ? std::string("refused") : reply.error);
		return false;
	}

	bool RemotePlugin::openAudioSources(const std::vector<AudioSource>& sources, bool editing)
	{
		rt::assertNotRealtime("RemotePlugin::openAudioSources");
		const std::scoped_lock calls(m_callMutex);
		const std::shared_ptr<Binding> current = binding();
		std::string error;
		if (sources.empty() || !current->created || current->active || !m_audioSources.empty())
			return false;
		m_audioSources = sources;
		m_editsAudio = editing;
		if (openIn(*current, error))
			return true;
		m_audioSources.clear();
		return false;
	}

	bool RemotePlugin::setMusicalContent(const MusicalContent& content)
	{
		rt::assertNotRealtime("RemotePlugin::setMusicalContent");
		const std::scoped_lock calls(m_callMutex);
		const std::shared_ptr<Binding> current = binding();
		std::string error;
		if (!current->created || !sendMusicalContent(*current, content, error))
			return false;
		m_musicalContent = content;
		return true;
	}

	bool RemotePlugin::describeIn(Binding& binding, PluginInfo& info, std::string& error) const
	{
		const HostConnection::Reply reply = call(binding, Message::Describe, {}, m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok || !read(reader, info))
		{
			error = reply.ok ? "the plugin host sent invalid plugin info" : reply.error;
			return false;
		}
		return true;
	}

	bool RemotePlugin::init()
	{
		rt::assertNotRealtime("RemotePlugin::init");
		const std::scoped_lock calls(m_callMutex);
		const std::shared_ptr<Binding> current = binding();
		if (current->created)
			return true; // another Create would leave this instance behind in the host, with this proxy as its listener
		PluginInfo info;
		std::string error;
		if (!create(*current, info, error))
		{
			logging::warning("Cannot create the plugin {}: {}", m_id, error);
			return false;
		}
		{
			const std::scoped_lock lock(m_mutex);
			m_descriptor = info.descriptor;
			m_descriptor.id = m_id;
			m_info = info;
			m_tail = info.tail;
			m_activatable = info.audioPortsActivatable;
			setParams(info);
		}
		if (!fetchRemoteControls(*current))
		{
			release(*current, failure() != Failure::None);
			return false;
		}
		return true;
	}

	bool RemotePlugin::setProcessMode(ProcessMode mode)
	{
		rt::assertNotRealtime("RemotePlugin::setProcessMode");
		// A quick query: it waits for a slow call of this plugin, e.g. a state transfer, only until its own deadline.
		// Then the instance gets the mode when it activates. (It waits for a time, not until one: libstdc++ under TSan
		// can't wait until a steady_clock time.)
		const auto deadline = std::chrono::steady_clock::now() + m_deadlines.query;
		m_wantedMode.store(mode, std::memory_order_relaxed);
		const std::unique_lock calls(m_callMutex, m_deadlines.query);
		if (!calls.owns_lock())
			return true;
		const auto left =
			std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
		return applyMode(*binding(), std::max(left, std::chrono::milliseconds(0)));
	}

	bool RemotePlugin::applyMode(Binding& binding, std::chrono::milliseconds timeout)
	{
		if (binding.active)
			return false;
		const ProcessMode mode = m_wantedMode.load(std::memory_order_relaxed);
		if (mode == m_mode)
			return true;
		if (binding.created)
		{
			Writer writer;
			writer.u8(static_cast<uint8_t>(mode));
			if (!call(binding, Message::SetProcessMode, writer.data(), timeout).ok)
				return false;
		}
		m_mode = mode;
		return true;
	}

	bool RemotePlugin::activateIn(Binding& binding, PluginInfo& info, std::string& error)
	{
		m_restartRequested = false; // this activation is the restart asked for before it
		// The ports as they are now: a state or the plugin itself may have changed them since they were cached.
		PluginInfo current;
		if (!describeIn(binding, current, error))
			return false;
		// Read from the host, so g_maxPluginChannels at most in each direction: the audio connection has room for all.
		const auto inputChannels = static_cast<uint32_t>(channelsOf(current.inputs));
		const auto outputChannels = static_cast<uint32_t>(channelsOf(current.outputs));
		try
		{
			binding.audio = ipc::Connection::create(audioConfig(inputChannels, outputChannels, m_maxFrames));
		}
		catch (const std::exception& exception)
		{
			error = exception.what(); // e.g. no room for the shared memory
			return false;
		}
		Writer writer;
		writer.f64(m_sampleRate);
		writer.u32(m_minFrames);
		writer.u32(m_maxFrames);
		writer.string(binding.audio.name());
		const HostConnection::Reply reply = call(binding, Message::Activate, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok || !read(reader, info))
		{
			if (reply.late) // it may still activate: deactivate it again
				binding.host->post(Message::Deactivate, binding.instance, {}, m_deadlines.query);
			else if (reply.ok) // active there, with ports or a latency that no plugin can have: deactivate it again
				call(binding, Message::Deactivate, {}, m_deadlines.job);
			error = reply.ok ? "the plugin host sent invalid plugin info" : reply.error;
			binding.audio = ipc::Connection();
			return false;
		}
		binding.audio.waitForPeer(std::chrono::nanoseconds::zero()); // the host opened it: its name can go
		if (channelsOf(info.inputs) != inputChannels || channelsOf(info.outputs) != outputChannels)
		{
			call(binding, Message::Deactivate, {}, m_deadlines.job);
			binding.audio = ipc::Connection();
			error = "the plugin changed its ports while it was activated";
			return false;
		}
		binding.inputPorts = channelsPerPort(info.inputs);
		binding.outputPorts = channelsPerPort(info.outputs);
		binding.inputChannels = inputChannels;
		binding.outputChannels = outputChannels;
		binding.started = false;
		binding.active = true;
		return true;
	}

	bool RemotePlugin::activate(double sampleRate, uint32_t minFrames, uint32_t maxFrames)
	{
		rt::assertNotRealtime("RemotePlugin::activate");
		const std::scoped_lock calls(m_callMutex);
		const std::shared_ptr<Binding> current = binding();
		if (!current->created || current->active)
			return false;
		// Kept for a failed plugin too: reload() activates it for them.
		m_wantedActive = true;
		m_sampleRate = sampleRate;
		m_minFrames = minFrames;
		m_maxFrames = maxFrames;
		if (failure() != Failure::None)
			return false;
		if (!applyMode(*current, m_deadlines.job))
		{
			logging::warning("Cannot set the process mode of the plugin {}", m_id);
			return false;
		}
		PluginInfo info;
		std::string error;
		const uint64_t since = appliedSince();
		const std::map<uint32_t, double> waiting = unprocessedValues(since);
		if (!activateIn(*current, info, error))
		{
			logging::warning("Cannot activate the plugin {}: {}", m_id, error);
			return false;
		}
		const std::vector<double> values = info.values;
		const bool replaced = applyInfo(std::move(info), true);
		applyReportedValues(values, since, waiting, replaced);
		fetchRemoteControls(*current);
		m_flags = 0;
		m_processing = false;
		publish(current.get());
		return true;
	}

	bool RemotePlugin::activeFor(double sampleRate, uint32_t maxFrames, ProcessMode mode)
	{
		const std::scoped_lock calls(m_callMutex);
		return binding()->active && m_sampleRate == sampleRate && m_maxFrames == maxFrames && m_mode == mode &&
			!m_restartRequested;
	}

	void RemotePlugin::deactivate()
	{
		rt::assertNotRealtime("RemotePlugin::deactivate");
		const std::scoped_lock calls(m_callMutex);
		m_wantedActive = false;
		const std::shared_ptr<Binding> current = binding();
		if (!current->active)
			return;
		publish(nullptr);
		m_processing = false;
		current->audio.close();
		if (failure() == Failure::None)
			call(*current, Message::Deactivate, {}, m_deadlines.job);
		current->audio = ipc::Connection();
		current->active = false;
		current->started = false;
		{
			const std::scoped_lock lock(m_mutex);
			// Voices are only valid while active.
			m_info.hasVoices = false;
			m_info.voices = VoiceInfo{};
		}
	}

	void RemotePlugin::release(Binding& binding, bool failed)
	{
		if (!binding.created)
			return;
		// A failed plugin's host is gone or hangs: it goes when its process ends.
		const bool reachable = !failed && !binding.host->exited() && !binding.host->hung();
		// A host that still carries out a call it didn't answer in time does this after it, without anyone waiting.
		const auto request = [&binding, this](Message message)
		{
			if (binding.unanswered)
				binding.host->post(message, binding.instance, {}, m_deadlines.query);
			else
				call(binding, message, {}, m_deadlines.job);
		};
		if (binding.active)
		{
			binding.audio.close();
			if (reachable)
				request(Message::Deactivate);
			binding.audio = ipc::Connection();
			binding.active = false;
		}
		if (reachable)
			request(Message::Destroy);
		binding.host->listen(binding.instance, {});
		binding.created = false;
	}

	void RemotePlugin::publish(Binding* binding)
	{
		m_live.store(binding);
		// The audio thread set m_busy before it read m_live: once the block under way has ended, no block uses the
		// old binding.
		awaitIdle();
	}

	void RemotePlugin::idle() noexcept
	{
		m_idled.fetch_add(1);
		m_busy.store(false, std::memory_order_release);
	}

	void RemotePlugin::awaitIdle() const
	{
		// Blocks may follow each other without a pause, e.g. while rendering offline: the count shows that one ended.
		const uint64_t idled = m_idled.load();
		while (m_busy.load() && m_idled.load() == idled)
			std::this_thread::sleep_for(std::chrono::microseconds(50));
	}

	void RemotePlugin::onNotification(std::function<void()> callback)
	{
		const std::scoped_lock lock(m_mutex);
		m_onNotification = std::move(callback);
	}

	void RemotePlugin::notified(
		Notification notification, uint32_t detail, uint32_t extra, const std::vector<uint8_t>& payload)
	{
		m_textSerial.fetch_add(1, std::memory_order_acq_rel); // whatever changed, a text may show it
		if (notification == Notification::RequestRestart)
		{
			m_restartRequested = true;
			if (m_host != nullptr)
				m_host->requestRestart(); // [any]
			return;
		}
		if (notification == Notification::RescanParams)
		{
			m_paramRescan.fetch_or(detail, std::memory_order_acq_rel);
		}
		else if (notification == Notification::RescanNotePorts)
		{
			m_notePortRescan.fetch_or(detail, std::memory_order_acq_rel);
		}
		else if (notification == Notification::GuiRequestResize)
		{
			m_guiResize.store((static_cast<uint64_t>(detail) << 32) | extra, std::memory_order_release);
		}
		else if (notification == Notification::GuiClosed)
		{
			m_guiClosed.store(static_cast<uint8_t>(detail != 0 ? 2 : 1), std::memory_order_release);
		}
		else if (notification == Notification::GuiFrameBounds)
		{
			Reader size(payload);
			const uint32_t width = size.u32();
			const uint32_t height = size.ok() ? size.u32() : 0;
			if (width != 0 && height != 0)
			{
				m_frameX.store(static_cast<int32_t>(detail), std::memory_order_relaxed);
				m_frameY.store(static_cast<int32_t>(extra), std::memory_order_relaxed);
				m_frameWidth.store(width, std::memory_order_relaxed);
				m_frameHeight.store(height, std::memory_order_relaxed);
			}
		}
		else if (notification == Notification::GuiFramePressed)
		{
			m_framePressed.store(true, std::memory_order_relaxed);
		}
		else if (notification == Notification::GuiKeyUnhandled)
		{
			const std::scoped_lock lock(m_mutex);
			if (m_keys.size() < g_maxPendingKeys)
				m_keys.push_back(unpackKey(detail, extra));
		}
		else if (notification == Notification::Playback)
		{
			PlaybackRequest request;
			Reader reader(payload);
			if (read(reader, request))
			{
				const std::scoped_lock lock(m_mutex);
				if (m_playbacks.size() < g_maxPendingPlaybacks)
					m_playbacks.push_back(request);
			}
		}
		m_notifications.fetch_or(uint32_t{1} << static_cast<uint32_t>(notification), std::memory_order_acq_rel);
		wake();
	}

	void RemotePlugin::wake()
	{
		std::function<void()> callback;
		{
			const std::scoped_lock lock(m_mutex);
			callback = m_onNotification;
		}
		if (callback)
			callback();
	}

	void RemotePlugin::asked(Question question)
	{
		const std::chrono::milliseconds wait{Reader(question.body).u32()}; // 0 if it is cut short
		question.wait = std::min(wait, g_answerTimeout);                   // whatever the host process says
		{
			// The host's main thread asks one question at a time, so when there are more, the plugin has given up on
			// the oldest while the job thread was busy, or the host misbehaves.
			const std::scoped_lock lock(m_mutex);
			if (m_questions.size() >= g_maxQuestions)
				m_questions.erase(m_questions.begin());
			m_questions.push_back(std::move(question));
		}
		wake();
	}

	void RemotePlugin::answerQuestions()
	{
		std::vector<Question> questions;
		std::shared_ptr<HostConnection> currentHost;
		uint32_t currentInstance = 0;
		{
			const std::scoped_lock lock(m_mutex);
			questions.swap(m_questions);
			currentHost = m_binding->host;
			currentInstance = m_binding->instance;
		}
		for (const Question& question : questions)
		{
			// The instance is gone or replaced, or has given up on the question and goes on without the menu: showing
			// one now would be wrong. The age is for a plugin that has given up without a later message of its host:
			// it hasn't returned to it yet, or asked outside a request, e.g. after a click in its editor.
			const std::shared_ptr<HostConnection> host = question.host.lock();
			if (!host || host != currentHost || question.instance != currentInstance || host->exited() ||
				!host->waitsFor(question.id) || std::chrono::steady_clock::now() - question.asked >= question.wait)
				continue;
			Writer writer;
			try
			{
				answer(question, writer);
			}
			catch (const std::exception& error)
			{
				logging::warning("The host's menu for the plugin {} failed: {}", m_id, std::string_view(error.what()));
				writer = Writer();
			}
			host->answer(question.instance, question.id, writer.data(), m_deadlines.query);
		}
	}

	void RemotePlugin::answer(const Question& question, Writer& writer) const
	{
		Reader reader(question.body);
		reader.u32(); // Question::wait
		const uint32_t param = question.type == Message::HostMenuCanPopup ? g_noParam : reader.u32();
		switch (question.type)
		{
		case Message::HostMenuPopulate:
		{
			std::vector<MenuItem> items;
			if (reader.ok() && m_hostContextMenu != nullptr && m_hostContextMenu->populateHostContextMenu(param, items))
			{
				writer.u8(1);
				write(writer, items);
			}
			return;
		}
		case Message::HostMenuPerform:
		{
			const uint32_t action = reader.u32();
			if (reader.ok() && m_hostContextMenu != nullptr)
				writer.u8(m_hostContextMenu->performHostContextMenuAction(param, action) ? 1 : 0);
			return;
		}
		case Message::HostMenuCanPopup:
			if (m_hostContextMenu != nullptr)
				writer.u8(m_hostContextMenu->hostContextMenuCanPopup() ? 1 : 0);
			return;
		case Message::HostMenuPopup:
		case Message::HostMenuPopupWith:
		{
			const auto x = static_cast<int32_t>(reader.u32());
			const auto y = static_cast<int32_t>(reader.u32());
			if (question.type == Message::HostMenuPopup)
			{
				if (reader.ok() && m_hostContextMenu != nullptr)
					writer.u8(m_hostContextMenu->hostContextMenuPopup(param, x, y) ? 1 : 0);
				return;
			}
			std::vector<MenuItem> items;
			if (read(reader, items) && validMenu(items) && m_hostMenuPopup != nullptr)
				writer.u32(m_hostMenuPopup->popUpHostMenu(param, items, x, y));
			return;
		}
		default:
			return;
		}
	}

	IpcStatistics RemotePlugin::ipcStatistics() const noexcept
	{
		IpcStatistics statistics;
		statistics.messagesSent = m_messagesSent.load(std::memory_order_relaxed);
		statistics.messagesReceived = m_messagesReceived.load(std::memory_order_relaxed);
		statistics.blocksSent = m_blocksSent.load(std::memory_order_relaxed);
		statistics.blocksReceived = m_blocksReceived.load(std::memory_order_relaxed);
		statistics.bytesSent = m_bytesSent.load(std::memory_order_relaxed);
		statistics.bytesReceived = m_bytesReceived.load(std::memory_order_relaxed);
		return statistics;
	}

	void RemotePlugin::sentMessage(uint64_t bytes) noexcept
	{
		m_messagesSent.fetch_add(1, std::memory_order_relaxed);
		m_bytesSent.fetch_add(bytes, std::memory_order_relaxed);
	}

	void RemotePlugin::receivedMessage(uint64_t bytes) noexcept
	{
		m_messagesReceived.fetch_add(1, std::memory_order_relaxed);
		m_bytesReceived.fetch_add(bytes, std::memory_order_relaxed);
	}

	bool RemotePlugin::refresh()
	{
		rt::assertNotRealtime("RemotePlugin::refresh");
		// First, and without m_callMutex: the plugin's main thread waits for the answers.
		answerQuestions();
		uint32_t bits = 0;
		uint32_t paramRescan = 0;
		uint32_t notePortRescan = 0;
		const auto has = [&bits](Notification notification)
		{ return (bits & (uint32_t{1} << static_cast<uint32_t>(notification))) != 0; };
		bool ok = true;
		{
			const std::scoped_lock calls(m_callMutex);
			if (m_trackInfoPending.load() && failure() == Failure::None)
				sendTrackInfo(*binding());
			bits = m_notifications.exchange(0, std::memory_order_acq_rel);
			paramRescan = m_paramRescan.exchange(0, std::memory_order_acq_rel);
			notePortRescan = m_notePortRescan.exchange(0, std::memory_order_acq_rel);
			if (bits == 0)
				return true;
			if ((has(Notification::RescanParams) || has(Notification::RescanAudioPorts) ||
					(has(Notification::RescanNotePorts) && (notePortRescan & HostNotePorts::All) != 0) ||
					has(Notification::LatencyChanged) || has(Notification::TailChanged) ||
					has(Notification::VoicesChanged)) &&
				failure() == Failure::None)
			{
				const std::shared_ptr<Binding> current = binding();
				PluginInfo info;
				std::string error;
				// The block under way when the rescan begins reaches the plugin before it reports its values. While
				// blocks run, or if the last one was late, the plugin surely has the changes up to the last answered
				// one, and else all but the dirty ones.
				awaitIdle();
				uint64_t since = m_changes;
				if (m_processing || m_busy || m_late)
					since = m_answered;
				ok = current->created && describeIn(*current, info, error);
				if (ok)
				{
					const std::vector<double> values = info.values;
					applyInfo(std::move(info), true);
					rescanValues(values, since);
					fetchRemoteControls(*current);
				}
				else
				{
					logging::warning("Cannot fetch what the plugin {} changed: {}", m_id, error);
				}
			}
		}
		// On to the engine, outside m_callMutex: its host extensions take the engine's own locks, which are held
		// while the engine calls back into the proxy.
		if (has(Notification::RescanParams) && m_hostParams != nullptr)
			m_hostParams->rescanParams(paramRescan);
		if (has(Notification::ParamFlush) && m_hostParams != nullptr)
			m_hostParams->requestParamFlush();
		if (has(Notification::RescanAudioPorts) && m_hostAudioPorts != nullptr)
			m_hostAudioPorts->rescanAudioPorts();
		if (has(Notification::RescanNotePorts) && m_hostNotePorts != nullptr)
			m_hostNotePorts->rescanNotePorts(notePortRescan);
		if (has(Notification::NoteNamesChanged) && m_hostNoteNames != nullptr)
			m_hostNoteNames->noteNamesChanged();
		if (has(Notification::LatencyChanged) && m_hostLatency != nullptr)
			m_hostLatency->latencyChanged();
		if (has(Notification::TailChanged) && m_hostTail != nullptr)
			m_hostTail->tailChanged();
		if (has(Notification::VoicesChanged) && m_hostVoices != nullptr)
			m_hostVoices->voiceInfoChanged();
		if (has(Notification::StateDirty) && m_hostState != nullptr)
			m_hostState->markStateDirty();
		if (has(Notification::GuiRequestResize))
		{
			if (const uint64_t resize = m_guiResize.exchange(0, std::memory_order_acq_rel);
				resize != 0 && m_hostGui != nullptr)
				m_hostGui->guiRequestResize(static_cast<uint32_t>(resize >> 32), static_cast<uint32_t>(resize));
		}
		if (has(Notification::GuiRequestShow) && m_hostGui != nullptr)
			m_hostGui->guiRequestShow();
		if (has(Notification::GuiRequestHide) && m_hostGui != nullptr)
			m_hostGui->guiRequestHide();
		if (has(Notification::GuiClosed))
		{
			if (const uint8_t closed = m_guiClosed.exchange(0, std::memory_order_acq_rel);
				closed != 0 && m_hostGui != nullptr)
				m_hostGui->guiClosed(closed == uint8_t{2});
		}
		if (has(Notification::GuiFrameBounds))
		{
			const int32_t x = m_frameX.load(std::memory_order_relaxed);
			const int32_t y = m_frameY.load(std::memory_order_relaxed);
			const uint32_t width = m_frameWidth.load(std::memory_order_relaxed);
			const uint32_t height = m_frameHeight.load(std::memory_order_relaxed);
			if (m_hostGui != nullptr)
				m_hostGui->guiFrameMoved(x, y, width, height);
		}
		if (has(Notification::GuiFramePressed))
		{
			if (m_framePressed.exchange(false, std::memory_order_acq_rel) && m_hostGui != nullptr)
				m_hostGui->guiFramePressed();
		}
		if (has(Notification::GuiKeyUnhandled))
		{
			std::vector<KeyEvent> keys;
			{
				const std::scoped_lock lock(m_mutex);
				keys.swap(m_keys);
			}
			if (m_hostGui != nullptr)
				for (const KeyEvent& key : keys)
					m_hostGui->guiKeyUnhandled(key);
		}
		if (has(Notification::Playback))
		{
			std::vector<PlaybackRequest> playbacks;
			{
				const std::scoped_lock lock(m_mutex);
				playbacks.swap(m_playbacks);
			}
			if (m_hostPlayback != nullptr)
				for (const PlaybackRequest& request : playbacks)
					m_hostPlayback->playbackRequest(request);
		}
		return ok;
	}

	void RemotePlugin::setParams(const PluginInfo& info)
	{
		m_info.params = info.params;
		m_paramIndex.clear();
		for (uint32_t i = 0; i < m_info.params.size(); ++i)
			m_paramIndex.emplace_back(m_info.params[i].id, i);
		std::sort(m_paramIndex.begin(), m_paramIndex.end());
		m_values = std::make_unique<std::atomic<double>[]>(m_info.params.size());
		m_dirty = std::make_unique<std::atomic<bool>[]>(m_info.params.size());
		m_changedAt = std::make_unique<std::atomic<uint64_t>[]>(m_info.params.size());
		for (size_t i = 0; i < m_info.params.size(); ++i)
			m_values[i].store(i < info.values.size() ? info.values[i] : m_info.params[i].defaultValue);
	}

	bool RemotePlugin::applyInfo(PluginInfo info, bool keepValues)
	{
		m_textSerial.fetch_add(1, std::memory_order_acq_rel);
		const std::scoped_lock lock(m_mutex);
		const bool active = m_binding->active;
		bool replaced = false;
		m_info.extensions = std::move(info.extensions);
		m_activatable = info.audioPortsActivatable;
		if (active)
		{
			m_info.latency = info.latency; // only valid while active
			m_info.hasVoices = info.hasVoices;
			m_info.voices = info.voices;
		}
		else
		{
			// Ports only change while inactive; an active plugin asks for a restart, and activate reads them again.
			m_info.inputs = std::move(info.inputs);
			m_info.outputs = std::move(info.outputs);
			m_info.noteInputs = std::move(info.noteInputs);
			m_info.noteOutputs = std::move(info.noteOutputs);
			m_info.hasVoices = false;
			m_info.voices = VoiceInfo{};
		}
		m_tail = info.tail;
		m_info.hardRealtime = info.hardRealtime;
		m_info.paramChangesInterpolated = info.paramChangesInterpolated;
		m_info.lowLatency = info.lowLatency;
		if (sameParams(m_info.params, info.params))
		{
			for (size_t i = 0; i < info.params.size(); ++i)
			{
				m_info.params[i] = info.params[i];
				// A move keeps the mirror: it holds the old instance's values, and those that changed since the state
				// was saved reach the new instance with its first block. That block may have run already, so the values
				// the new instance reported before it can be older than the mirror's. A rescan takes them over itself.
				if (i < info.values.size() && !keepValues)
					m_values[i].store(info.values[i], std::memory_order_relaxed);
			}
		}
		else if (!active)
		{
			setParams(info);
			replaced = true;
		}
		else
		{
			logging::warning(
				"The plugin {} changed its parameters while active; ignored until it is deactivated", m_id);
		}
		return replaced;
	}

	uint64_t RemotePlugin::appliedSince() const noexcept
	{
		// A block under way, or one not answered in time, may reach the plugin after a load or activation: what
		// changed since the last answered block is newer than the values it reports. Between blocks, only changes
		// since now are. m_changes first: a block that begins after makes a newer change, which the busy check then
		// keeps.
		const uint64_t changes = m_changes.load(std::memory_order_acquire);
		if (m_busy.load(std::memory_order_acquire) || m_late.load(std::memory_order_acquire))
			return m_answered.load(std::memory_order_acquire);
		return changes;
	}

	void RemotePlugin::applyReportedValues(
		const std::vector<double>& values, uint64_t since, const std::map<uint32_t, double>& waiting, bool replaced)
	{
		const std::scoped_lock lock(m_mutex);
		if (values.size() != m_paramIndex.size())
			return;
		const uint64_t done = nextChange();
		uint64_t kept = 0;
		bool resync = false;
		bool changed = false;
		for (size_t i = 0; i < values.size(); ++i)
		{
			const uint32_t id = m_info.params[i].id;
			bool stay = false;
			if (replaced)
			{
				const auto old = waiting.find(id);
				if (old != waiting.end())
				{
					m_values[i].store(old->second, std::memory_order_release);
					stay = true;
				}
			}
			else
			{
				double seen = m_values[i].load(std::memory_order_acquire);
				uint64_t changedAt = m_changedAt[i].load(std::memory_order_acquire);
				if (unprocessed(static_cast<uint32_t>(i), since))
				{
					stay = true;
				}
				else if (seen != values[i])
				{
					if (!m_changedAt[i].compare_exchange_strong(changedAt, done, std::memory_order_acq_rel) ||
						!m_values[i].compare_exchange_strong(seen, values[i], std::memory_order_acq_rel))
						stay = true;
					else
						changed = true;
				}
			}
			if (stay)
			{
				if (kept == 0)
					kept = nextChange();
				m_changedAt[i].store(kept, std::memory_order_release);
				m_dirty[i].store(true, std::memory_order_release);
				resync = true;
				changed = true;
			}
			else if (replaced)
			{
				m_changedAt[i].store(done, std::memory_order_release);
				changed = true;
			}
		}
		if (resync && m_binding != nullptr)
			m_binding->resync = true;
		if (changed)
			m_textSerial.fetch_add(1, std::memory_order_acq_rel);
	}

	const uint32_t* RemotePlugin::paramOf(const Event& event) const noexcept
	{
		if (!isCoreEvent(event) || event.type != EventType::ParamValue || isPerNote(event))
			return nullptr;
		const auto found =
			std::lower_bound(m_paramIndex.begin(), m_paramIndex.end(), std::pair<uint32_t, uint32_t>(event.param, 0));
		return found != m_paramIndex.end() && found->first == event.param ? &found->second : nullptr;
	}

	void RemotePlugin::mirror(const Event& event, uint64_t change, bool markDirty) noexcept
	{
		const uint32_t* const index = paramOf(event);
		if (index == nullptr)
			return;
		m_changedAt[*index] = change;
		if (m_values[*index].exchange(event.value, std::memory_order_acq_rel) != event.value)
			m_textSerial.fetch_add(1, std::memory_order_acq_rel);
		if (markDirty)
			m_dirty[*index] = true;
	}

	void RemotePlugin::rescanValues(const std::vector<double>& values, uint64_t since)
	{
		// The audio thread may mirror a newer value at any time: it notes the change before it stores the value, so
		// one that changed since the rescan began is either noted or no longer the one replaced, and stays. Only an
		// equal value sent again at that moment can lose. A dirty value may not have reached the plugin, which reports
		// an older one: it stays too.
		const std::scoped_lock lock(m_mutex);
		if (values.size() != m_paramIndex.size())
			return;
		for (size_t i = 0; i < values.size(); ++i)
		{
			double seen = m_values[i].load(std::memory_order_acquire);
			if (!unprocessed(static_cast<uint32_t>(i), since))
				m_values[i].compare_exchange_strong(seen, values[i]);
		}
	}

	bool RemotePlugin::unprocessed(uint32_t index, uint64_t processed) const noexcept
	{
		// A resync notes the change before it clears the dirty flag, so a value it sends meanwhile has one of the two.
		return m_dirty[index].load() || m_changedAt[index].load() > processed;
	}

	std::map<uint32_t, double> RemotePlugin::unprocessedValues(uint64_t processed) const
	{
		std::map<uint32_t, double> values;
		const std::scoped_lock lock(m_mutex);
		for (const auto& [id, index] : m_paramIndex)
			if (unprocessed(index, processed))
				values[id] = m_values[index].load(std::memory_order_acquire);
		return values;
	}

	void RemotePlugin::markUnprocessed(Binding& binding, uint64_t processed)
	{
		for (uint32_t i = 0; i < m_paramIndex.size(); ++i)
			if (unprocessed(i, processed))
				m_dirty[i] = true;
		binding.resync = true;
	}

	bool RemotePlugin::has(std::string_view extension) const
	{
		const std::scoped_lock lock(m_mutex);
		return std::find(m_info.extensions.begin(), m_info.extensions.end(), extension) != m_info.extensions.end();
	}

	void* RemotePlugin::extension(std::string_view id)
	{
		// Track info changes always go to the stub, which answers the plugin's HostTrackInfo with them.
		if (id == TrackInfoListener::extensionId())
			return static_cast<TrackInfoListener*>(this);
		if (id == ParamTextQuery::extensionId())
			return static_cast<ParamTextQuery*>(this);
		if (id == GuiCapture::extensionId())
			return has(Gui::extensionId()) ? static_cast<GuiCapture*>(this) : nullptr;
		if (id == GuiDock::extensionId())
			return has(Gui::extensionId()) ? static_cast<GuiDock*>(this) : nullptr;
		if (id == GuiFrame::extensionId())
			return has(Gui::extensionId()) ? static_cast<GuiFrame*>(this) : nullptr;
		if (!has(id))
			return nullptr;
		return provide<AudioPorts, ConfigurableAudioPorts, AudioPortsActivation, NotePorts, NoteNames, Params, State,
			Presets, Latency, Tail, Render, KeySwitches, Voices, ContextMenu, MenuPopup, RemoteControls, Gui,
			TrackInfoListener, LowLatency, NoteExpressions, RandomAccess>(this, id);
	}

	void RemotePlugin::fail(Failure failure, bool caused) noexcept
	{
		const uint8_t desired = static_cast<uint8_t>(failure) | (caused ? g_failureCaused : 0);
		uint8_t expected = 0;
		if (m_failure.compare_exchange_strong(expected, desired, std::memory_order_acq_rel))
			m_epoch.fetch_add(1, std::memory_order_acq_rel);
	}

	bool RemotePlugin::startProcessing() noexcept
	{
		if (failure() != Failure::None)
			return false;
		bool started = false;
		m_lateEvents.clear(); // of a run before, whose gestures ended with it
		m_busy.store(true);
		if (Binding* live = m_live.load(); live != nullptr)
		{
			// Only a plugin that refused to start isn't started. If Start came too late, or the host couldn't take
			// it yet, the next block carries it; the host ignores a Start while it processes.
			bool refused = false;
			if (!live->started)
			{
				const Exchanged start = exchange(*live, nullptr, Start, m_noEvents, nullptr);
				live->started = start.status != ProcessStatus::Error;
				refused = start.sent && !start.late && !live->started;
			}
			started = !refused && failure() == Failure::None;
		}
		idle();
		m_processing.store(started, std::memory_order_release);
		return started;
	}

	void RemotePlugin::stopProcessing() noexcept
	{
		m_busy.store(true);
		// A Start that came too late may still have started it.
		bool sent = false;
		if (Binding* live = m_live.load();
			live != nullptr && (live->started || m_processing.load(std::memory_order_relaxed)))
		{
			if (failure() == Failure::None)
				sent = exchange(*live, nullptr, Stop, m_noEvents, nullptr).sent;
			live->started = false;
		}
		m_stopSent.store(sent, std::memory_order_relaxed);
		idle();
		m_processing.store(false, std::memory_order_release);
	}

	void RemotePlugin::reset() noexcept
	{
		m_flags |= Reset;
	}

	ProcessStatus RemotePlugin::process(const Process& process) noexcept
	{
		ProcessStatus status = ProcessStatus::Error;
		m_tookBlock = false;
		if (failure() == Failure::None && m_processing.load(std::memory_order_relaxed))
		{
			m_busy.store(true);
			if (Binding* live = m_live.load(); live != nullptr)
			{
				if (process.frames <= m_maxFrames)
				{
					// After a late start or a move, the instance starts with the block itself, so the block keeps its
					// events like any other. Until a block is answered in time, each one carries Start again; the host
					// ignores it while it processes.
					const uint32_t flags = m_flags | (live->started ? 0U : static_cast<uint32_t>(Start));
					const Exchanged block = exchange(*live, &process, flags, process.eventsIn, &process.eventsOut);
					status = block.status;
					live->started = live->started || status != ProcessStatus::Error;
					m_tookBlock = block.sent;
					// A block the host never got lost its notes and audio: the next one resets the plugin, so no
					// note hangs. For a plugin that keeps its voices then, the slot sends the lost note-offs again.
					m_flags = block.sent ? 0 : m_flags | Reset;
				}
			}
			idle();
		}
		if (status == ProcessStatus::Error)
			silence(process);
		return status;
	}

	void RemotePlugin::flushParams(const EventList& in, EventList& out) noexcept
	{
		rt::assertNotRealtime("RemotePlugin::flushParams");
		if (failure() != Failure::None)
			return;
		if (m_processing.load(std::memory_order_acquire))
		{
			// [main, not audio] A block without frames. This isn't the audio thread: it waits for the host's late
			// answers and for the plugin to take the events (up to Deadlines::job), as a save may need them in its
			// state, so it must not be called on an audio thread. A Start that didn't get through rides along.
			m_busy.store(true);
			if (Binding* live = m_live.load(); live != nullptr)
			{
				const uint32_t flags = Flush | (live->started ? 0U : static_cast<uint32_t>(Start));
				const Exchanged block = exchange(*live, nullptr, flags, in, &out, m_deadlines.job);
				live->started = live->started || block.status != ProcessStatus::Error;
			}
			idle();
			return;
		}
		// [main]
		try
		{
			// Dirty until the plugin has them, so nothing takes them for its values meanwhile.
			uint64_t change = 0;
			std::shared_ptr<Binding> current;
			{
				const std::scoped_lock lock(m_mutex);
				change = nextChange();
				for (const Event& event : in)
					mirror(event, change, true);
				current = m_binding;
			}
			Writer writer;
			write(writer, in);
			// The host refuses it until its audio thread handled a Stop that came too late: the flush waits for that,
			// within its deadline. A change the host never takes goes with the next block, after a start.
			const auto deadline = std::chrono::steady_clock::now() + m_deadlines.query;
			HostConnection::Reply reply = call(*current, Message::FlushParams, writer.data(), m_deadlines.query);
			while (!reply.ok && reply.error == g_processingError)
			{
				const auto remaining =
					std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
				if (m_processing.load(std::memory_order_acquire) || !m_stopSent.load(std::memory_order_relaxed) ||
					remaining <= std::chrono::milliseconds(1))
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				reply = call(*current, Message::FlushParams, writer.data(), remaining);
			}
			Reader reader(reply.body);
			const size_t before = out.size();
			const bool answered = reply.ok && read(reader, out);
			const std::scoped_lock lock(m_mutex);
			const uint64_t done = flushed(*current, in, change, reply.ok);
			for (size_t i = before; answered && i < out.size(); ++i)
			{
				const uint32_t* const index = paramOf(out[i]);
				const uint64_t last = index != nullptr ? m_changedAt[*index].load() : 0;
				if (last <= change || last == done) // else a block changed it after the flush
					mirror(out[i], done);
			}
		}
		catch (const std::exception& error)
		{
			logging::error("Flushing the parameters of {} failed: {}", m_id, error.what());
		}
	}

	bool RemotePlugin::resync(Binding& binding, const EventList& in, uint32_t& count) noexcept
	{
		// The parameters that changed while the instance moved, at the block's start, with the mirror's values.
		if (!binding.resync.exchange(false, std::memory_order_acq_rel))
			return true;
		size_t room = g_maxValues - std::min(in.size(), g_maxValues);
		const uint64_t change = nextChange();
		for (const auto& [id, index] : m_paramIndex)
		{
			if (!m_dirty[index].load())
				continue;
			if (room == 0)
			{
				binding.resync.store(true, std::memory_order_release); // the rest goes with the next blocks
				return true;
			}
			--room;
			m_changedAt[index] = change;
			if (!m_dirty[index].exchange(false))
				continue;
			Event event;
			event.type = EventType::ParamValue;
			event.param = id;
			event.value = m_values[index].load(std::memory_order_relaxed);
			if (!binding.audio.sendEvent(static_cast<uint16_t>(AudioMessage::Event), g_version, &event, sizeof(event)))
				return false;
			sentMessage(sizeof(event));
			++count;
		}
		return true;
	}

	bool RemotePlugin::flushResync(Binding& binding)
	{
		if (!binding.resync.exchange(false, std::memory_order_acq_rel))
			return true; // the audio thread sent them
		EventList events(g_maxValues, 0, 0);
		do
		{
			events.clear();
			uint64_t change = 0;
			{
				const std::scoped_lock lock(m_mutex);
				change = nextChange();
				for (const auto& [id, index] : m_paramIndex)
				{
					if (events.size() == events.capacity())
						break;
					if (!m_dirty[index].load())
						continue;
					m_changedAt[index] = change;
					Event event;
					event.type = EventType::ParamValue;
					event.param = id;
					event.value = m_values[index].load(std::memory_order_acquire);
					events.push(event);
				}
			}
			if (events.empty())
				return true;
			Writer writer;
			write(writer, events);
			const bool taken = call(binding, Message::FlushParams, writer.data(), m_deadlines.query).ok;
			const std::scoped_lock lock(m_mutex);
			flushed(binding, events, change, taken);
			if (!taken)
				return false; // e.g. it started processing meanwhile: its first block takes them
		} while (events.size() == events.capacity());
		return true;
	}

	uint64_t RemotePlugin::flushed(const Binding& binding, const EventList& events, uint64_t change, bool taken)
	{
		const uint64_t done = nextChange();
		for (const Event& event : events)
		{
			const uint32_t* const index = paramOf(event);
			if (index == nullptr)
				continue;
			if (taken && &binding == m_binding.get())
			{
				m_dirty[*index] = false;
				uint64_t seen = change;
				if (m_changedAt[*index].compare_exchange_strong(seen, done) || seen == done)
					continue;
				m_dirty[*index] = true; // changed meanwhile, maybe by a block the host never got: the newer value goes
			}
			m_binding->resync = true;
		}
		m_textSerial.fetch_add(1, std::memory_order_acq_rel); // a text asked for meanwhile may be the old one
		return done;
	}

	bool RemotePlugin::sendEvents(ipc::Connection& audio, const EventList& events, uint32_t& count) noexcept
	{
		const uint64_t change = nextChange();
		for (const Event& event : events)
		{
			mirror(event, change);
			if (!audio.sendEvent(static_cast<uint16_t>(AudioMessage::Event), g_version, &event, sizeof(event)))
				return false;
			sentMessage(sizeof(event));
			++count;
			if (isCoreEvent(event) && event.type == EventType::Sysex)
			{
				if (!audio.sendEvent(
						static_cast<uint16_t>(AudioMessage::SysexBytes), g_version, events.bytes(event), event.data[1]))
					return false;
				sentMessage(event.data[1]);
				++count;
			}
		}
		return true;
	}

	ipc::WaitResult RemotePlugin::waitForAnswer(
		ipc::Connection& audio, uint64_t sequence, std::chrono::nanoseconds timeout) noexcept
	{
		// One deadline for all of it, however many late answers come first.
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		const auto remaining = [deadline]
		{ return std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero()); };
		while (m_late)
		{
			const ipc::WaitResult wait = audio.waitForBlock(remaining());
			if (wait != ipc::WaitResult::Ready)
				return wait;
			ipc::AudioBlock answer;
			if (audio.receiveBlock(answer) != ipc::ReadStatus::Ok ||
				static_cast<int64_t>(sequence - answer.sequence) <= 0)
				break; // not a late one
			if (!keepLate(audio, answer))
			{
				fail(Failure::Protocol, true);
				return ipc::WaitResult::PeerClosed;
			}
			audio.releaseBlock();
		}
		return audio.waitForAnswer(sequence, remaining());
	}

	bool RemotePlugin::keepLate(ipc::Connection& audio, const ipc::AudioBlock& answer) noexcept
	{
		// At most the two blocks before are unanswered when a block goes out: a host with more late answers than its
		// ring holds makes them up, and could go on for ever.
		if (++m_lateAnswers > audio.config().blockSlots)
			return false;
		// Its audio and notes belong to a block that was silence. But the plugin's own parameter changes and gestures
		// still hold: without a gesture's end, touch automation would go on recording. A value that changed since that
		// block went out is newer than the plugin's then, and stays.
		const uint64_t sent = m_sentChanges[answer.sequence % m_sentChanges.size()];
		for (uint32_t i = 0; i < answer.eventCount; ++i)
		{
			ipc::MessageHeader header;
			if (audio.receiveEvent(header, m_message.data(), m_message.size()) != ipc::ReadStatus::Ok)
				return false;
			receivedMessage(header.size);
			if (header.type != static_cast<uint16_t>(AudioMessage::Event) || header.size != sizeof(Event))
				continue;
			Event event;
			std::memcpy(&event, m_message.data(), sizeof(event));
			if (!isCoreEvent(event) ||
				(event.type != EventType::ParamValue && event.type != EventType::ParamGestureBegin &&
					event.type != EventType::ParamGestureEnd))
				continue;
			if (const uint32_t* const index = paramOf(event);
				index != nullptr && !mirrorLate(*index, event.value, sent))
				continue;
			event.offset = 0;
			m_lateEvents.push(event);
		}
		m_textSerial.fetch_add(1, std::memory_order_acq_rel);
		return true;
	}

	bool RemotePlugin::mirrorLate(uint32_t index, double value, uint64_t sent) noexcept
	{
		// With the block's own number, not a new one: the plugin's next value, of this answer or of the next late one,
		// isn't older and replaces this one. While a start waits, the main thread may flush a newer value at any time:
		// it notes the change before it stores the value, so one of the exchanges fails or its value comes later.
		double seen = m_values[index].load(std::memory_order_acquire);
		uint64_t changed = m_changedAt[index];
		return !m_dirty[index] && changed <= sent && m_changedAt[index].compare_exchange_strong(changed, sent) &&
			m_values[index].compare_exchange_strong(seen, value);
	}

	void RemotePlugin::dropCrashed() noexcept
	{
		const size_t count = m_lateEvents.size();
		m_lateEvents.clear();
		for (size_t i = 0; i < count; ++i)
		{
			const Event event = m_lateEvents[i]; // stays until a push replaces it, and none is ahead of this
			const uint32_t* const index = paramOf(event);
			if (event.type != EventType::ParamGestureBegin && (index == nullptr || m_values[*index] == event.value))
				m_lateEvents.push(event);
		}
	}

	void RemotePlugin::missed(Binding& binding, std::chrono::steady_clock::time_point sent) noexcept
	{
		// A late block is silence for this plugin only. A plugin late for longer than Deadlines::hang hangs: no new
		// plugins go to its host, and the host's other plugins fail at their next block. A pause in processing that
		// long, e.g. while stopped, starts a new run of late blocks.
		if (!m_late || sent - m_lastSent >= m_deadlines.hang)
			m_lateSince = sent;
		m_late = true;
		m_lastSent = sent;
		if (std::chrono::steady_clock::now() - m_lateSince >= m_deadlines.hang)
		{
			fail(Failure::Deadline, true);
			binding.host->markHung();
		}
	}

	void RemotePlugin::keep(Binding& binding, const EventList& in) noexcept
	{
		// A block the host never got: its parameter changes go with the next block that it gets, with the mirror's
		// values, and its other events are lost.
		const uint64_t change = nextChange();
		for (const Event& event : in)
			mirror(event, change, true);
		binding.resync.store(true, std::memory_order_release);
	}

	RemotePlugin::Exchanged RemotePlugin::exchange(Binding& binding, const Process* process, uint32_t flags,
		const EventList& in, EventList* out, std::chrono::nanoseconds patient) noexcept
	{
		Exchanged result;
		// A host that is gone or hangs fails its plugins at once, without waiting for a deadline per plugin.
		if (binding.host->exited())
		{
			fail(Failure::HostGone);
			return result;
		}
		if (binding.host->hung())
		{
			fail(Failure::Deadline);
			return result;
		}
		if (std::exchange(binding.reloaded, false))
			dropCrashed();
		m_lateAnswers = 0;
		const auto sentAt = std::chrono::steady_clock::now();
		const uint64_t textSerial = m_textSerial.load(std::memory_order_relaxed);
		ipc::Connection& audio = binding.audio;
		ipc::AudioBlock block;
		if (patient > std::chrono::nanoseconds::zero())
		{
			// A call that can wait (not the audio thread's block): take the late answers still in the way of the
			// outgoing slot, waiting for a slow host to answer them before the new block goes out.
			const auto deadline = sentAt + patient;
			for (;;)
			{
				if (audio.beginBlock(block))
					break;
				const auto now = std::chrono::steady_clock::now();
				if (now >= deadline)
				{
					keep(binding, in);
					missed(binding, sentAt);
					return result;
				}
				const ipc::WaitResult wait = audio.waitForBlock(std::min(deadline - now, g_slice));
				if (wait == ipc::WaitResult::PeerClosed)
				{
					fail(Failure::HostGone);
					return result;
				}
				if (wait != ipc::WaitResult::Ready)
				{
					if (binding.host->exited())
					{
						fail(Failure::HostGone);
						return result;
					}
					if (binding.host->hung())
					{
						fail(Failure::Deadline);
						return result;
					}
					continue;
				}
				ipc::AudioBlock answer;
				if (audio.receiveBlock(answer) != ipc::ReadStatus::Ok ||
					static_cast<int64_t>(answer.sequence - m_sequence) > 0 || !keepLate(audio, answer))
				{
					fail(Failure::Protocol, true);
					return result;
				}
				audio.releaseBlock();
			}
		}
		else if (!audio.beginBlock(block)) // the host still has the two blocks before: it is far behind, or hangs
		{
			keep(binding, in);
			missed(binding, sentAt);
			return result;
		}
		if (m_late)
		{
			// Answers that came too late are taken out before the next block goes out: the host can't answer a block
			// while the answer ring is full of them, and would drop it unprocessed. They are taken once the slot
			// is taken, since the host answers a block before it frees its slot: the answer to the block that freed
			// it is in then, and only the block ahead of this one can still be answered before it.
			const ipc::WaitResult drained = waitForAnswer(audio, m_sequence + 1, std::chrono::nanoseconds::zero());
			if (drained == ipc::WaitResult::PeerClosed)
			{
				fail(Failure::HostGone);
				return result;
			}
			if (drained == ipc::WaitResult::Ready) // an answer to a block that was never sent
			{
				fail(Failure::Protocol, true);
				return result;
			}
		}

		// The block's messages: its info with the inputs' constant masks, the transport, the events.
		ProcessInfo info;
		info.flags = flags;
		if (process != nullptr)
		{
			info.steadyTime = process->steadyTime;
			info.mode = static_cast<uint8_t>(process->mode);
			info.portCount = static_cast<uint8_t>(std::min<uint32_t>(process->audioInputCount, g_maxPorts));
			info.transportCount =
				static_cast<uint16_t>(std::min<uint32_t>(process->transportCount, g_maxTransportSegments));
		}
		// The parameters a move left behind go first; a block without frames then flushes them.
		const bool resyncing = binding.resync.load(std::memory_order_acquire);
		if (process == nullptr && resyncing)
			info.flags |= Flush;
		std::memcpy(m_message.data(), &info, sizeof(info));
		for (uint32_t port = 0; port < info.portCount; ++port)
			std::memcpy(m_message.data() + sizeof(info) + (port * sizeof(uint64_t)),
				&process->audioInputs[port].constantMask, sizeof(uint64_t));
		uint32_t count = 1;
		const auto infoSize = static_cast<uint32_t>(sizeof(info) + (info.portCount * sizeof(uint64_t)));
		bool sent =
			audio.sendEvent(static_cast<uint16_t>(AudioMessage::ProcessInfo), g_version, m_message.data(), infoSize);
		if (sent)
			sentMessage(infoSize);
		for (uint32_t i = 0; sent && i < info.transportCount; ++i, ++count)
		{
			sent = audio.sendEvent(static_cast<uint16_t>(AudioMessage::Transport), g_version, &process->transport[i],
				sizeof(TransportSegment));
			if (sent)
				sentMessage(sizeof(TransportSegment));
		}
		// Not if the main thread left some only now: without Flush, the host would drop them.
		sent = sent && (!resyncing || resync(binding, in, count)) && sendActivations(audio, count) &&
			sendEvents(audio, in, count);
		if (!sent) // the host doesn't read its event ring
		{
			fail(Failure::Protocol, true);
			return result;
		}

		// The inputs, port after port, each with the channels the instance was activated with: never more than the
		// block has, whatever the ports say.
		const uint32_t frames = process != nullptr ? process->frames : 0;
		const uint32_t room = audio.config().maxChannels;
		uint32_t channel = 0;
		for (uint32_t port = 0; port < binding.inputPorts.size(); ++port)
		{
			const AudioBuffer* buffer =
				process != nullptr && port < process->audioInputCount ? &process->audioInputs[port] : nullptr;
			for (uint32_t c = 0; c < binding.inputPorts[port] && channel < room; ++c, ++channel)
			{
				float* samples = block.channel(channel);
				if (buffer != nullptr && c < buffer->channelCount)
					std::memcpy(samples, buffer->channels[c], frames * sizeof(float));
				else
					std::fill(samples, samples + frames, 0.0f);
			}
		}
		block.sequence = ++m_sequence;
		m_sentChanges[m_sequence % m_sentChanges.size()] = m_changes;
		block.position =
			process != nullptr && process->transportCount > 0 ? process->transport[0].transport.position : 0;
		block.frames = frames;
		block.channels = binding.inputChannels;
		block.eventCount = count;
		audio.sendBlock(block);
		m_blocksSent.fetch_add(1, std::memory_order_relaxed);
		m_bytesSent.fetch_add(uint64_t{std::min(block.frames, audio.config().maxFrames)} *
				std::min(block.channels, audio.config().maxChannels) * sizeof(float),
			std::memory_order_relaxed);
		result.sent = true;

		// The answer, until the deadline: a number of block periods, or the offline deadline.
		const bool offline =
			m_mode == ProcessMode::Offline || (process != nullptr && process->mode == ProcessMode::Offline);
		const auto deadline = sentAt +
			(patient > std::chrono::nanoseconds::zero()
					? patient
					: m_deadlines.forBlock(process != nullptr ? frames : m_maxFrames, m_sampleRate, offline));
		for (;;)
		{
			const auto remaining =
				std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero());
			const ipc::WaitResult wait =
				waitForAnswer(audio, block.sequence, std::min<std::chrono::nanoseconds>(remaining, g_slice));
			if (wait == ipc::WaitResult::Ready)
				break;
			if (wait == ipc::WaitResult::PeerClosed || binding.host->exited())
			{
				fail(Failure::HostGone);
				return result;
			}
			if (binding.host->hung())
			{
				fail(Failure::Deadline);
				return result;
			}
			if (remaining <= g_slice)
			{
				// Silence for this block. Its answer, when it comes, is dropped by the next block's wait, so it never
				// mixes into a later block; of the output events it carries only the parameter changes and gestures
				// go with that block's (keepLate).
				result.late = true;
				missed(binding, sentAt);
				return result;
			}
		}
		m_late = false;
		m_lastSent = sentAt;
		ipc::AudioBlock reply;
		if (audio.receiveBlock(reply) != ipc::ReadStatus::Ok)
		{
			fail(Failure::Protocol, true);
			return result;
		}
		m_blocksReceived.fetch_add(1, std::memory_order_relaxed);
		m_bytesReceived.fetch_add(uint64_t{reply.frames} * reply.channels * sizeof(float), std::memory_order_relaxed);
		if (out != nullptr)
		{
			for (const Event& event : m_lateEvents)
				out->push(event);
			m_lateEvents.clear();
		}
		const bool valid = readReply(binding, reply, process, out, result.status);
		if (m_textSerial.load(std::memory_order_relaxed) != textSerial)
			m_textSerial.fetch_add(1, std::memory_order_acq_rel); // a text asked for meanwhile may be the old one
		audio.releaseBlock();
		if (!valid)
		{
			fail(Failure::Protocol, true);
			result.status = ProcessStatus::Error;
		}
		if (result.status != ProcessStatus::Error)
		{
			const uint64_t changes = m_changes;
			m_answered = changes;
			if (process != nullptr) // values flushed without audio may still wait in the plugin
				m_processed = changes;
		}
		return result;
	}

	bool RemotePlugin::readReply(Binding& binding, const ipc::AudioBlock& reply, const Process* process, EventList* out,
		ProcessStatus& status) noexcept
	{
		status = ProcessStatus::Error;
		Event sysex;
		bool pendingSysex = false;
		for (uint32_t i = 0; i < reply.eventCount; ++i)
		{
			ipc::MessageHeader header;
			if (binding.audio.receiveEvent(header, m_message.data(), m_message.size()) != ipc::ReadStatus::Ok)
				return false;
			receivedMessage(header.size);
			switch (static_cast<AudioMessage>(header.type))
			{
			case AudioMessage::Result:
			{
				if (header.size < sizeof(ProcessResult))
					return false;
				ProcessResult result;
				std::memcpy(&result, m_message.data(), sizeof(result));
				if (result.status <= static_cast<uint8_t>(ProcessStatus::Sleep))
					status = static_cast<ProcessStatus>(result.status);
				const uint32_t masks = std::min<uint32_t>(
					result.portCount, static_cast<uint32_t>((header.size - sizeof(result)) / sizeof(uint64_t)));
				for (uint32_t port = 0; process != nullptr && port < masks && port < process->audioOutputCount; ++port)
					std::memcpy(&process->audioOutputs[port].constantMask,
						m_message.data() + sizeof(result) + (port * sizeof(uint64_t)), sizeof(uint64_t));
				if (result.droppedEvents > 0)
					logging::warning("The plugin {} lost {} output events", m_id, result.droppedEvents);
				if ((result.flags & RequestProcess) != 0 && m_host != nullptr)
					m_host->requestProcess();
				if ((result.flags & RequestParamFlush) != 0 && m_hostParams != nullptr)
					m_hostParams->requestParamFlush();
				break;
			}
			case AudioMessage::Event:
			{
				if (header.size != sizeof(Event))
					return false;
				Event event;
				std::memcpy(&event, m_message.data(), sizeof(event));
				if (isCoreEvent(event) && static_cast<uint8_t>(event.type) > static_cast<uint8_t>(EventType::Sysex))
					return false;
				pendingSysex = isCoreEvent(event) && event.type == EventType::Sysex;
				if (pendingSysex)
				{
					sysex = event;
				}
				else
				{
					mirror(event, nextChange());
					if (out != nullptr)
						out->push(event);
				}
				break;
			}
			case AudioMessage::SysexBytes:
				if (pendingSysex && out != nullptr)
					out->pushSysex(
						sysex.offset, sysex.port, reinterpret_cast<const uint8_t*>(m_message.data()), header.size);
				pendingSysex = false;
				break;
			default: // from a newer minor version
				break;
			}
		}
		if (process == nullptr)
			return reply.frames == 0;

		// The outputs, port after port, as the inputs.
		if (reply.frames != process->frames || reply.channels != binding.outputChannels)
			return false;
		const uint32_t room = binding.audio.config().maxChannels;
		uint32_t channel = 0;
		for (uint32_t port = 0; port < binding.outputPorts.size(); ++port)
		{
			const AudioBuffer* buffer = port < process->audioOutputCount ? &process->audioOutputs[port] : nullptr;
			for (uint32_t c = 0; c < binding.outputPorts[port] && channel < room; ++c, ++channel)
			{
				if (buffer != nullptr && c < buffer->channelCount)
					std::memcpy(buffer->channels[c], reply.channel(channel), process->frames * sizeof(float));
			}
			for (uint32_t c = binding.outputPorts[port]; buffer != nullptr && c < buffer->channelCount; ++c)
				std::fill(buffer->channels[c], buffer->channels[c] + process->frames, 0.0f);
		}
		return true;
	}

	uint32_t RemotePlugin::audioPortCount(bool input) const
	{
		const std::scoped_lock lock(m_mutex);
		return static_cast<uint32_t>(input ? m_info.inputs.size() : m_info.outputs.size());
	}

	bool RemotePlugin::audioPortInfo(bool input, uint32_t index, AudioPortInfo& info) const
	{
		const std::scoped_lock lock(m_mutex);
		const std::vector<AudioPortInfo>& ports = input ? m_info.inputs : m_info.outputs;
		if (index >= ports.size())
			return false;
		info = ports[index];
		return true;
	}

	uint32_t RemotePlugin::notePortCount(bool input) const
	{
		const std::scoped_lock lock(m_mutex);
		return static_cast<uint32_t>(input ? m_info.noteInputs.size() : m_info.noteOutputs.size());
	}

	bool RemotePlugin::notePortInfo(bool input, uint32_t index, NotePortInfo& info) const
	{
		const std::scoped_lock lock(m_mutex);
		const std::vector<NotePortInfo>& ports = input ? m_info.noteInputs : m_info.noteOutputs;
		if (index >= ports.size())
			return false;
		info = ports[index];
		return true;
	}

	bool RemotePlugin::applyAudioPortRequests(const std::vector<AudioPortRequest>& requests)
	{
		rt::assertNotRealtime("RemotePlugin::applyAudioPortRequests");
		const std::scoped_lock calls(m_callMutex);
		Writer writer;
		write(writer, requests);
		const std::shared_ptr<Binding> current = binding();
		const HostConnection::Reply reply =
			call(*current, Message::ConfigureAudioPorts, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool applied = reader.u8() != 0;
		if (!applied || !reader.ok())
			return false;
		// Kept, the last request per port, so a new instance gets the same layout after a move or a reload.
		for (const AudioPortRequest& request : requests)
		{
			const auto same =
				std::find_if(m_portRequests.begin(), m_portRequests.end(), [&](const AudioPortRequest& kept)
					{ return kept.input == request.input && kept.index == request.index; });
			if (same != m_portRequests.end())
				*same = request;
			else
				m_portRequests.push_back(request);
		}
		// The ports are read at once, not only when the plugin asks for a rescan: neither CLAP nor the plugin API
		// requires it to, and an activation that follows must see the new layout.
		PluginInfo info;
		std::string error;
		if (!describeIn(*current, info, error))
		{
			logging::warning("Cannot read the ports of the plugin {}: {}", m_id, error);
			return false;
		}
		applyInfo(std::move(info), true);
		return true;
	}

	bool RemotePlugin::audioPortsActivatableWhileProcessing() const
	{
		return m_activatable.load(std::memory_order_relaxed);
	}

	bool RemotePlugin::setAudioPortActive(bool input, uint32_t index, bool active)
	{
		rt::assertNotRealtime("RemotePlugin::setAudioPortActive");
		const std::scoped_lock calls(m_callMutex);
		Writer writer;
		writer.u8(input ? 1 : 0);
		writer.u32(index);
		writer.u8(active ? 1 : 0);
		const HostConnection::Reply reply =
			call(*binding(), Message::SetAudioPortActive, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool switched = reader.u8() != 0;
		if (!switched || !reader.ok())
			return false;
		keepPortActive(input, index, active);
		return true;
	}

	void RemotePlugin::keepPortActive(bool input, uint32_t index, bool active) noexcept
	{
		if (index < g_maxPorts)
			m_portActive[(input ? 0 : g_maxPorts) + index].store(active ? 2 : 1, std::memory_order_relaxed);
	}

	bool RemotePlugin::setAudioPortActiveWhileProcessing(bool input, uint32_t index, bool active) noexcept
	{
		if (failure() != Failure::None || !m_processing.load(std::memory_order_relaxed) ||
			!m_activatable.load(std::memory_order_relaxed) || m_activationCount >= m_activations.size())
			return false;
		m_activations[m_activationCount++] = PendingActivation{input, index, active};
		keepPortActive(input, index, active);
		return true;
	}

	bool RemotePlugin::voiceInfo(VoiceInfo& info) const
	{
		const std::scoped_lock lock(m_mutex);
		if (!m_info.hasVoices)
			return false;
		info = m_info.voices;
		return true;
	}

	bool RemotePlugin::populateContextMenu(uint32_t param, std::vector<MenuItem>& items)
	{
		rt::assertNotRealtime("RemotePlugin::populateContextMenu");
		Writer writer;
		writer.u32(param);
		const HostConnection::Reply reply = call(*binding(), Message::ContextMenu, writer.data(), m_deadlines.query);
		items.clear();
		if (!reply.ok)
			return false;
		Reader reader(reply.body);
		if (reader.u8() != 0 && read(reader, items) && reader.ok())
			return true;
		items.clear(); // nothing half read
		return false;
	}

	bool RemotePlugin::performContextMenuAction(uint32_t param, uint32_t action)
	{
		rt::assertNotRealtime("RemotePlugin::performContextMenuAction");
		Writer writer;
		writer.u32(param);
		writer.u32(action);
		const HostConnection::Reply reply =
			call(*binding(), Message::ContextMenuAction, writer.data(), m_deadlines.query);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool performed = reader.u8() != 0;
		return performed && reader.ok();
	}

	void RemotePlugin::hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept
	{
		try
		{
			rt::assertNotRealtime("RemotePlugin::hostMenuClosed");
			const std::shared_ptr<Binding> current = binding();
			if (!current->created || failure() != Failure::None) // created first: then the host is set for good
				return;
			Writer writer;
			writer.u32(popup);
			writer.u8(chosen ? 1 : 0);
			writer.u32(action);
			current->host->post(Message::HostMenuClosed, current->instance, writer.data(), m_deadlines.query);
			if (chosen)
				m_textSerial.fetch_add(1, std::memory_order_acq_rel); // the plugin's entry may change what texts say
		}
		catch (const std::exception& error)
		{
			logging::warning(
				"Cannot tell the plugin {} that its menu closed: {}", m_id, std::string_view(error.what()));
		}
	}

	std::vector<RemoteControlsPage> RemotePlugin::remoteControlsPages()
	{
		rt::assertNotRealtime("RemotePlugin::remoteControlsPages");
		const std::scoped_lock lock(m_mutex);
		return m_remoteControls;
	}

	bool RemotePlugin::fetchRemoteControls(Binding& binding)
	{
		if (!has(RemoteControls::extensionId()))
		{
			const std::scoped_lock lock(m_mutex);
			m_remoteControls.clear();
			return true;
		}
		const HostConnection::Reply reply = call(binding, Message::RemoteControls, {}, m_deadlines.query);
		if (!reply.ok)
		{
			logging::warning("Cannot read the remote controls of {}: {}", m_id, reply.error);
			return false;
		}
		Reader reader(reply.body);
		std::vector<RemoteControlsPage> pages;
		if (!read(reader, pages) || !reader.ok())
		{
			logging::warning("The plugin host sent invalid remote controls for {}", m_id);
			return false;
		}
		const std::scoped_lock lock(m_mutex);
		m_remoteControls = std::move(pages);
		return true;
	}

	bool RemotePlugin::guiIsApiSupported(WindowApi api, bool floating) const
	{
		rt::assertNotRealtime("RemotePlugin::guiIsApiSupported");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.u8(static_cast<uint8_t>(api));
		writer.u8(floating ? 1 : 0);
		const HostConnection::Reply reply =
			call(*binding(), Message::GuiIsApiSupported, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiCreate(WindowApi api, bool floating)
	{
		rt::assertNotRealtime("RemotePlugin::guiCreate");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.u8(static_cast<uint8_t>(api));
		writer.u8(floating ? 1 : 0);
		const HostConnection::Reply reply = call(*binding(), Message::GuiCreate, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		const bool created = reply.ok && reader.u8() != 0 && reader.ok();
		if (created)
			m_waylandEditor = api == WindowApi::Wayland;
		return created;
	}

	void RemotePlugin::guiDestroy()
	{
		rt::assertNotRealtime("RemotePlugin::guiDestroy");
		if (!has(Gui::extensionId()))
			return;
		m_waylandEditor = false;
		static_cast<void>(call(*binding(), Message::GuiDestroy, {}, m_deadlines.job));
	}

	bool RemotePlugin::guiSetScale(double scale)
	{
		rt::assertNotRealtime("RemotePlugin::guiSetScale");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.f64(scale);
		// A job, as the host process may make the editor again for it.
		const HostConnection::Reply reply = call(*binding(), Message::GuiSetScale, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiSize(uint32_t& width, uint32_t& height) const
	{
		rt::assertNotRealtime("RemotePlugin::guiSize");
		if (!has(Gui::extensionId()))
			return false;
		const HostConnection::Reply reply = call(*binding(), Message::GuiSize, {}, m_deadlines.query);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool sized = reader.u8() != 0;
		const uint32_t reportedWidth = reader.u32();
		const uint32_t reportedHeight = reader.u32();
		if (!reader.ok() || !sized)
			return false;
		width = reportedWidth;
		height = reportedHeight;
		return true;
	}

	bool RemotePlugin::guiCanResize() const
	{
		rt::assertNotRealtime("RemotePlugin::guiCanResize");
		if (!has(Gui::extensionId()))
			return false;
		const HostConnection::Reply reply = call(*binding(), Message::GuiCanResize, {}, m_deadlines.query);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiAdjustSize(uint32_t& width, uint32_t& height) const
	{
		rt::assertNotRealtime("RemotePlugin::guiAdjustSize");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.u32(width);
		writer.u32(height);
		const HostConnection::Reply reply = call(*binding(), Message::GuiAdjustSize, writer.data(), m_deadlines.query);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool adjusted = reader.u8() != 0;
		const uint32_t adjustedWidth = reader.u32();
		const uint32_t adjustedHeight = reader.u32();
		if (!reader.ok() || !adjusted)
			return false;
		width = adjustedWidth;
		height = adjustedHeight;
		return true;
	}

	bool RemotePlugin::guiSetSize(uint32_t width, uint32_t height)
	{
		rt::assertNotRealtime("RemotePlugin::guiSetSize");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.u32(width);
		writer.u32(height);
		const HostConnection::Reply reply = call(*binding(), Message::GuiSetSize, writer.data(), m_deadlines.query);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiSetParent(const WindowHandle& parent)
	{
		rt::assertNotRealtime("RemotePlugin::guiSetParent");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		write(writer, parent);
		const HostConnection::Reply reply = call(*binding(), Message::GuiSetParent, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiSetTransient(const WindowHandle& owner)
	{
		rt::assertNotRealtime("RemotePlugin::guiSetTransient");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		write(writer, owner);
		const HostConnection::Reply reply =
			call(*binding(), Message::GuiSetTransient, writer.data(), m_deadlines.query);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiShow()
	{
		rt::assertNotRealtime("RemotePlugin::guiShow");
		if (!has(Gui::extensionId()))
			return false;
		// A job, as the host process embeds the editor first, and many plugins build their whole view then.
		const HostConnection::Reply reply = call(*binding(), Message::GuiShow, {}, m_deadlines.job);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiHide()
	{
		rt::assertNotRealtime("RemotePlugin::guiHide");
		if (!has(Gui::extensionId()))
			return false;
		const HostConnection::Reply reply = call(*binding(), Message::GuiHide, {}, m_deadlines.query);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiCapture(EditorImage& image, std::string& error) const
	{
		rt::assertNotRealtime("RemotePlugin::guiCapture");
		// A job, as the editor paints itself.
		const HostConnection::Reply reply = call(*binding(), Message::GuiCapture, {}, m_deadlines.job);
		error = reply.error;
		if (!reply.ok)
			return false;
		Reader reader(reply.body);
		image.width = reader.u32();
		image.height = reader.u32();
		image.pixels = reader.bytes();
		if (reader.ok() && !image.pixels.empty() &&
			image.pixels.size() == static_cast<uint64_t>(image.width) * image.height * 4)
			return true;
		error = "the plugin host sent an invalid picture of the editor";
		return false;
	}

	bool RemotePlugin::guiDock(const EditorArea* area)
	{
		rt::assertNotRealtime("RemotePlugin::guiDock");
		const EditorArea place = area != nullptr ? *area : EditorArea{};
		Writer writer;
		writer.u8(area != nullptr ? 1 : 0);
		writer.u32(static_cast<uint32_t>(place.x));
		writer.u32(static_cast<uint32_t>(place.y));
		writer.u32(place.width);
		writer.u32(place.height);
		writer.u64(place.window);
		// A job, as an editor may build its view anew for another size.
		const HostConnection::Reply reply = call(*binding(), Message::GuiDock, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiSetAllowWindowResize(bool allow)
	{
		rt::assertNotRealtime("RemotePlugin::guiSetAllowWindowResize");
		if (!has(Gui::extensionId()))
			return false;
		Writer writer;
		writer.u8(allow ? 1 : 0);
		const HostConnection::Reply reply =
			call(*binding(), Message::GuiSetAllowWindowResize, writer.data(), m_deadlines.query);
		Reader reader(reply.body);
		return reply.ok && reader.u8() != 0 && reader.ok();
	}

	bool RemotePlugin::guiFrameBounds(EditorArea& bounds) const
	{
		rt::assertNotRealtime("RemotePlugin::guiFrameBounds");
		if (!has(Gui::extensionId()))
			return false;
		const HostConnection::Reply reply = call(*binding(), Message::GuiFrameBounds, {}, m_deadlines.query);
		if (!reply.ok)
			return false;
		Reader reader(reply.body);
		const bool framed = reader.u8() != 0;
		const auto x = static_cast<int32_t>(reader.u32());
		const auto y = static_cast<int32_t>(reader.u32());
		const uint32_t width = reader.u32();
		const uint32_t height = reader.u32();
		if (!reader.ok() || !framed || width == 0 || height == 0)
			return false;
		bounds = {x, y, width, height};
		return true;
	}

	void RemotePlugin::trackInfoChanged()
	{
		rt::assertNotRealtime("RemotePlugin::trackInfoChanged");
		// A quick query, as setProcessMode() is: behind a slow call of this plugin, e.g. a state transfer, it goes
		// as a job instead, through refresh(). A failed plugin gets it when it is reloaded.
		m_trackInfoPending.store(true);
		if (failure() != Failure::None)
			return;
		const std::unique_lock calls(m_callMutex, m_deadlines.query);
		if (calls.owns_lock())
		{
			sendTrackInfo(*binding());
			return;
		}
		std::function<void()> callback;
		{
			const std::scoped_lock lock(m_mutex);
			callback = m_onNotification;
		}
		if (callback)
			callback();
	}

	bool RemotePlugin::trackInfo(TrackInfo& info) const
	{
		return m_hostTrackInfo != nullptr && m_hostTrackInfo->trackInfo(info);
	}

	void RemotePlugin::sendTrackInfo(Binding& binding)
	{
		m_trackInfoPending.store(false);
		TrackInfo info;
		if (!binding.created || !trackInfo(info))
			return;
		Writer writer;
		write(writer, info);
		call(binding, Message::TrackInfo, writer.data(), m_deadlines.query);
		m_textSerial.fetch_add(1, std::memory_order_acq_rel);
	}

	bool RemotePlugin::replayPorts(Binding& binding, PluginInfo& info, std::string& error)
	{
		bool replayed = false;
		if (!m_portRequests.empty())
		{
			Writer writer;
			write(writer, m_portRequests);
			const HostConnection::Reply reply =
				call(binding, Message::ConfigureAudioPorts, writer.data(), m_deadlines.job);
			Reader reader(reply.body);
			if (!reply.ok || reader.u8() == 0 || !reader.ok())
			{
				error =
					"cannot configure the plugin's audio ports: " + (reply.ok ? std::string("refused") : reply.error);
				return false;
			}
			replayed = true;
		}
		for (uint32_t i = 0; i < m_portActive.size(); ++i)
		{
			const uint8_t state = m_portActive[i].load(std::memory_order_relaxed);
			if (state == 0)
				continue;
			Writer writer;
			writer.u8(i < g_maxPorts ? 1 : 0);
			writer.u32(i % g_maxPorts);
			writer.u8(state == 2 ? 1 : 0);
			const HostConnection::Reply reply =
				call(binding, Message::SetAudioPortActive, writer.data(), m_deadlines.job);
			Reader reader(reply.body);
			if (!reply.ok || reader.u8() == 0 || !reader.ok())
			{
				error = "cannot switch the plugin's audio port: " + (reply.ok ? std::string("refused") : reply.error);
				return false;
			}
			replayed = true;
		}
		bool lowLatency = false;
		bool hasLowLatency = false;
		{
			const std::scoped_lock lock(m_mutex);
			lowLatency = m_info.lowLatency;
			hasLowLatency = std::find(m_info.extensions.begin(), m_info.extensions.end(), LowLatency::extensionId()) !=
				m_info.extensions.end();
		}
		if (lowLatency && hasLowLatency)
		{
			Writer writer;
			writer.u8(1);
			const HostConnection::Reply reply = call(binding, Message::SetLowLatency, writer.data(), m_deadlines.job);
			Reader reader(reply.body);
			if (!reply.ok || reader.u8() == 0 || !reader.ok())
			{
				error = "cannot turn on the plugin's low-latency mode: " +
					(reply.ok ? std::string("refused") : reply.error);
				return false;
			}
			replayed = true;
		}
		return !replayed || describeIn(binding, info, error);
	}

	bool RemotePlugin::sendActivations(ipc::Connection& audio, uint32_t& count) noexcept
	{
		for (uint32_t i = 0; i < m_activationCount; ++i)
		{
			const PendingActivation& activation = m_activations[i];
			std::array<uint8_t, 6> message{};
			message[0] = activation.input ? 1 : 0;
			std::memcpy(message.data() + 1, &activation.index, sizeof(activation.index));
			message[5] = activation.active ? 1 : 0;
			if (!audio.sendEvent(static_cast<uint16_t>(AudioMessage::SetAudioPortActive), g_version, message.data(),
					static_cast<uint32_t>(message.size())))
				return false;
			sentMessage(message.size());
			++count;
		}
		m_activationCount = 0;
		return true;
	}

	uint32_t RemotePlugin::paramCount() const
	{
		const std::scoped_lock lock(m_mutex);
		return static_cast<uint32_t>(m_info.params.size());
	}

	bool RemotePlugin::paramInfo(uint32_t index, ParamInfo& info) const
	{
		const std::scoped_lock lock(m_mutex);
		if (index >= m_info.params.size())
			return false;
		info = m_info.params[index];
		return true;
	}

	bool RemotePlugin::paramChangesInterpolated() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_info.paramChangesInterpolated;
	}

	bool RemotePlugin::paramValue(uint32_t param, double& value) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto found =
			std::lower_bound(m_paramIndex.begin(), m_paramIndex.end(), std::pair<uint32_t, uint32_t>(param, 0));
		if (found == m_paramIndex.end() || found->first != param)
			return false;
		value = m_values[found->second].load(std::memory_order_relaxed);
		return true;
	}

	uint32_t RemotePlugin::latency() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_info.latency;
	}

	bool RemotePlugin::hasHardRealtimeRequirement() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_info.hardRealtime;
	}

	bool RemotePlugin::setLowLatency(bool enabled)
	{
		rt::assertNotRealtime("RemotePlugin::setLowLatency");
		const std::scoped_lock calls(m_callMutex);
		const std::shared_ptr<Binding> current = binding();
		if (!current->created || current->active)
			return false;
		Writer writer;
		writer.u8(enabled ? 1 : 0);
		const HostConnection::Reply reply = call(*current, Message::SetLowLatency, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		const bool accepted = reader.u8() != 0 && reader.ok();
		if (accepted)
		{
			const std::scoped_lock lock(m_mutex);
			m_info.lowLatency = enabled;
		}
		return accepted;
	}

	bool RemotePlugin::lowLatency() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_info.lowLatency;
	}

	bool RemotePlugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		// parameter.list and the views ask for every parameter's text again and again. A text may depend on more than
		// its value, such as another parameter or the channel's name, and few plugins tell their host then, so any
		// change the proxy knows of drops all texts.
		const uint64_t serial = m_textSerial.load(std::memory_order_acquire);
		const bool cached = !std::isnan(value); // which has no place in an ordered map
		if (cached)
		{
			const std::scoped_lock lock(m_textMutex);
			if (m_textsSerial != serial || m_texts.size() >= g_maxTexts)
				m_texts.clear();
			m_textsSerial = serial;
			if (const auto known = m_texts.find({param, value}); known != m_texts.end())
			{
				text = known->second;
				m_textUnanswered.store(false, std::memory_order_relaxed);
				return true;
			}
		}
		Writer writer;
		writer.u32(param);
		writer.f64(value);
		const std::shared_ptr<Binding> current = binding();
		const HostConnection::Reply reply = call(*current, Message::ParamToText, writer.data(), m_deadlines.query);
		m_textUnanswered.store(reply.late || failure() != Failure::None || (current->host && current->host->exited()),
			std::memory_order_relaxed);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		text = reader.text();
		if (!reader.ok())
			return false;
		const std::scoped_lock lock(m_textMutex);
		if (cached && m_textsSerial == serial)
			m_texts.insert_or_assign({param, value}, text);
		return true;
	}

	bool RemotePlugin::paramTextUnanswered() const noexcept
	{
		return m_textUnanswered.load(std::memory_order_relaxed);
	}

	std::vector<KeySwitch> RemotePlugin::keySwitches()
	{
		const HostConnection::Reply reply = call(*binding(), Message::KeySwitches, {}, m_deadlines.query);
		std::vector<KeySwitch> list;
		if (!reply.ok)
			return list;
		Reader reader(reply.body);
		const uint32_t count = reader.count(sizeof(uint32_t) + sizeof(uint16_t));
		for (uint32_t i = 0; i < count && reader.ok(); ++i)
		{
			KeySwitch each;
			each.name = reader.text();
			each.key = static_cast<int16_t>(reader.u16());
			list.push_back(std::move(each));
		}
		if (!reader.ok())
			list.clear();
		return list;
	}

	std::vector<NoteExpressionInfo> RemotePlugin::noteExpressions(uint32_t port, uint32_t channel)
	{
		Writer writer;
		writer.u32(port);
		writer.u32(channel);
		const HostConnection::Reply reply =
			call(*binding(), Message::NoteExpressions, writer.data(), m_deadlines.query);
		std::vector<NoteExpressionInfo> list;
		if (!reply.ok)
			return list;
		Reader reader(reply.body);
		const uint32_t count = reader.count((6 * sizeof(uint32_t)) + (3 * sizeof(double)));
		for (uint32_t i = 0; i < count && reader.ok(); ++i)
		{
			NoteExpressionInfo each;
			each.id = reader.u32();
			each.name = reader.text();
			each.shortName = reader.text();
			each.unit = reader.text();
			each.minValue = reader.f64();
			each.maxValue = reader.f64();
			each.defaultValue = reader.f64();
			each.stepCount = reader.u32();
			each.flags = reader.u32();
			// A plugin's mistakes stay out of the engine. Comparisons with a value that is no number are false.
			const bool known = each.id <= expressionId(NoteExpression::Pressure) || each.id >= g_firstPluginExpression;
			if (known && std::isfinite(each.minValue) && std::isfinite(each.maxValue) &&
				each.minValue < each.maxValue && each.defaultValue >= each.minValue &&
				each.defaultValue <= each.maxValue)
				list.push_back(std::move(each));
		}
		if (!reader.ok())
			list.clear();
		return list;
	}

	std::vector<NoteName> RemotePlugin::noteNames()
	{
		const HostConnection::Reply reply = call(*binding(), Message::NoteNames, {}, m_deadlines.query);
		std::vector<NoteName> list;
		if (!reply.ok)
			return list;
		Reader reader(reply.body);
		const uint32_t count = reader.count(sizeof(uint32_t) + (3 * sizeof(uint16_t)));
		for (uint32_t i = 0; i < count && reader.ok(); ++i)
		{
			NoteName each;
			each.name = reader.text();
			each.port = static_cast<int16_t>(reader.u16());
			each.channel = static_cast<int16_t>(reader.u16());
			each.key = static_cast<int16_t>(reader.u16());
			list.push_back(std::move(each));
		}
		if (!reader.ok())
			list.clear();
		return list;
	}

	bool RemotePlugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		Writer writer;
		writer.u32(param);
		writer.string(text);
		const std::shared_ptr<Binding> current = binding();
		const HostConnection::Reply reply = call(*current, Message::TextToParam, writer.data(), m_deadlines.query);
		m_textUnanswered.store(reply.late || failure() != Failure::None || (current->host && current->host->exited()),
			std::memory_order_relaxed);
		Reader reader(reply.body);
		if (!reply.ok)
			return false;
		value = reader.f64();
		return reader.ok();
	}

	bool RemotePlugin::saveState(std::vector<uint8_t>& data, StateContext context)
	{
		rt::assertNotRealtime("RemotePlugin::saveState");
		const std::scoped_lock calls(m_callMutex);
		// Values that wait for a block belong to the state.
		if (!m_processing.load(std::memory_order_acquire) && !flushResync(*binding()))
			logging::warning("The state of {} is saved without parameter values that still wait for it", m_id);
		const uint64_t processed = m_processed;
		Writer writer;
		writer.u8(static_cast<uint8_t>(context));
		const HostConnection::Reply reply = call(*binding(), Message::SaveState, writer.data(), m_deadlines.job);
		if (!reply.ok)
		{
			logging::warning("Cannot save the state of {}: {}", m_id, reply.error);
			return false;
		}
		Reader reader(reply.body);
		data = reader.bytes();
		if (!reader.ok())
			return false;
		// A preset may leave data out, such as an FST plugin's other programs, so a reload can't start from one.
		if (context == StateContext::Preset)
			return true;
		// The engine keeps the last whole state it saved of every remote plugin, to reload a failed one with it.
		m_lastState = data;
		m_lastUnprocessed = unprocessedValues(processed); // after the state, so none is older than the state's
		m_hasState = true;
		return true;
	}

	bool RemotePlugin::loadIn(Binding& binding, const std::vector<uint8_t>& state, PluginInfo& info, std::string& error)
	{
		Writer writer;
		writer.u8(static_cast<uint8_t>(StateContext::Project));
		writer.bytes(state.data(), state.size());
		const HostConnection::Reply reply = call(binding, Message::LoadState, writer.data(), m_deadlines.job);
		Reader reader(reply.body);
		if (!reply.ok || !read(reader, info))
		{
			error = reply.ok ? "the plugin host sent invalid plugin info" : "cannot load the state: " + reply.error;
			return false;
		}
		return true;
	}

	bool RemotePlugin::loadState(const uint8_t* data, size_t size, StateContext context)
	{
		rt::assertNotRealtime("RemotePlugin::loadState");
		const std::scoped_lock calls(m_callMutex);
		Writer writer;
		writer.u8(static_cast<uint8_t>(context));
		writer.bytes(data, size);
		const uint64_t since = appliedSince();
		const std::map<uint32_t, double> waiting = unprocessedValues(since);
		const HostConnection::Reply reply = call(*binding(), Message::LoadState, writer.data(), m_deadlines.job);
		PluginInfo info;
		Reader reader(reply.body);
		if (!reply.ok || !read(reader, info))
		{
			logging::warning("Cannot load the state of {}: {}", m_id, reply.ok ? "invalid plugin info" : reply.error);
			return false;
		}
		const std::vector<double> values = info.values;
		const bool replaced = applyInfo(std::move(info), true);
		applyReportedValues(values, since, waiting, replaced);
		fetchRemoteControls(*binding());
		// The state it was loaded with is the one the engine knows of it, so a reload brings it back with that.
		if (data != nullptr)
			m_lastState.assign(data, data + size);
		else
			m_lastState.clear();
		m_lastUnprocessed.clear();
		m_hasState = true;
		return true;
	}

	std::vector<PresetInfo> RemotePlugin::presets()
	{
		rt::assertNotRealtime("RemotePlugin::presets");
		const std::scoped_lock calls(m_callMutex);
		const HostConnection::Reply reply = call(*binding(), Message::Presets, {}, m_deadlines.job);
		std::vector<PresetInfo> list;
		if (!reply.ok)
		{
			logging::warning("Cannot list the presets of {}: {}", m_id, reply.error);
			return list;
		}
		Reader reader(reply.body);
		const uint32_t count = reader.count(5 * sizeof(uint32_t));
		list.reserve(std::min<uint32_t>(count, 65536));
		for (uint32_t i = 0; i < count && reader.ok(); ++i)
		{
			PresetInfo preset;
			if (!read(reader, preset))
				break;
			// The engine names a preset to the plugin by these, and it can't keep them if they aren't UTF-8.
			if (text::isUtf8(preset.location) && text::isUtf8(preset.key))
				list.push_back(std::move(preset));
			else
				logging::warning(
					"The preset {} of {} is left out: its location or key isn't valid UTF-8", preset.name, m_id);
		}
		if (!reader.ok())
			list.clear();
		return list;
	}

	bool RemotePlugin::loadPreset(const PresetInfo& preset)
	{
		rt::assertNotRealtime("RemotePlugin::loadPreset");
		const std::scoped_lock calls(m_callMutex);
		Writer writer;
		write(writer, preset);
		const uint64_t since = appliedSince();
		const std::map<uint32_t, double> waiting = unprocessedValues(since);
		const HostConnection::Reply reply = call(*binding(), Message::LoadPreset, writer.data(), m_deadlines.job);
		PluginInfo info;
		Reader reader(reply.body);
		if (!reply.ok || !read(reader, info))
		{
			logging::warning("Cannot load the preset of {}: {}", m_id, reply.ok ? "invalid plugin info" : reply.error);
			return false;
		}
		const std::vector<double> values = info.values;
		const bool replaced = applyInfo(std::move(info), true);
		applyReportedValues(values, since, waiting, replaced);
		fetchRemoteControls(*binding());
		return true;
	}

	bool RemotePlugin::moveTo(std::shared_ptr<HostConnection> host, std::string& error)
	{
		rt::assertNotRealtime("RemotePlugin::moveTo");
		const std::scoped_lock calls(m_callMutex);
		if (failure() != Failure::None)
		{
			error = std::string("the plugin failed: ") + toString(failure());
			return false;
		}
		const std::shared_ptr<Binding> old = binding();
		if (host == old->host)
			return true;
		if (!old->created)
		{
			const std::scoped_lock lock(m_mutex);
			old->host = std::move(host);
			return true;
		}

		// The state may lack the values of blocks after this one, and those that wait or were only flushed: the new
		// instance gets them too.
		const uint64_t processed = m_processed;
		if (!m_processing.load(std::memory_order_acquire))
			flushResync(*old);
		// Before the state is saved: the first block after a start may run meanwhile, too late for the state.
		// If the last block before it was late, its answer may still bring values, which have that block's number.
		const uint64_t described = m_late ? m_answered : m_changes;
		const bool processing = m_processing.load(std::memory_order_acquire);
		std::vector<uint8_t> state;
		const bool hasState = has(State::extensionId());
		if (hasState)
		{
			Writer writer;
			writer.u8(static_cast<uint8_t>(StateContext::Project));
			const HostConnection::Reply reply = call(*old, Message::SaveState, writer.data(), m_deadlines.job);
			Reader reader(reply.body);
			if (reply.ok)
				state = reader.bytes();
			if (!reply.ok || !reader.ok())
			{
				error = "cannot save the plugin's state: " + (reply.ok ? std::string("invalid reply") : reply.error);
				return false;
			}
			m_lastState = state;
			m_lastUnprocessed = unprocessedValues(processed);
			m_hasState = true;
		}
		// While no block runs, the state may lack values the old instance reports: a VST3 plugin's processor only
		// learns a flushed value with its next block.
		PluginInfo oldInfo;
		if (!processing && !describeIn(*old, oldInfo, error))
			return false;
		auto fresh = std::make_shared<Binding>();
		fresh->host = std::move(host);
		PluginInfo info;
		bool ok = create(*fresh, info, error);
		if (ok && hasState)
			ok = loadIn(*fresh, state, info, error);
		if (ok)
			ok = replayPorts(*fresh, info, error);
		if (ok)
		{
			const std::scoped_lock lock(m_mutex);
			if (!sameParams(info.params, m_info.params) || channelsOf(info.inputs) != channelsOf(m_info.inputs) ||
				channelsOf(info.outputs) != channelsOf(m_info.outputs))
			{
				error = "the plugin has other ports or parameters in the other host";
				ok = false;
			}
		}
		if (ok && m_mode != ProcessMode::Realtime)
		{
			Writer writer;
			writer.u8(static_cast<uint8_t>(m_mode));
			const HostConnection::Reply reply = call(*fresh, Message::SetProcessMode, writer.data(), m_deadlines.job);
			ok = reply.ok;
			if (!ok)
				error = "cannot set the process mode: " + reply.error;
		}
		PluginInfo activeInfo;
		if (ok && old->active)
		{
			ok = activateIn(*fresh, activeInfo, error) && activeInfo.inputs.size() == old->inputPorts.size() &&
				activeInfo.outputs.size() == old->outputPorts.size();
			if (!ok && error.empty())
				error = "the plugin has other ports in the other host";
		}
		if (ok)
			ok = fetchRemoteControls(*fresh);
		if (!ok)
		{
			if (error.empty())
				error = "cannot read the plugin's remote controls";
			release(*fresh, false);
			return false;
		}

		// Take over between two blocks. The parameters that changed since the state was saved go with the new
		// instance's first blocks, or below if it doesn't process. So do the values the state lacks, as the old
		// instance reports them: the mirror's can be rounded differently, or outdated if the plugin changed one without
		// telling. A newer value that a block or a flush mirrors meanwhile stays, as in rescanValues, and is marked
		// here, or goes to the new instance itself.
		const uint64_t handover = m_processed;
		{
			const std::scoped_lock lock(m_mutex);
			if (sameParams(oldInfo.params, m_info.params))
			{
				for (size_t i = 0; i < m_info.params.size(); ++i)
				{
					double seen = m_values[i].load(std::memory_order_acquire);
					if ((m_info.params[i].flags & ParamInfo::ReadOnly) == 0 && oldInfo.values[i] != info.values[i] &&
						!unprocessed(static_cast<uint32_t>(i), described) &&
						m_values[i].compare_exchange_strong(seen, oldInfo.values[i]))
						m_dirty[i] = true;
				}
			}
			markUnprocessed(*fresh, processed);
			m_binding = fresh;
		}
		if (old->active)
		{
			publish(fresh.get());
			const std::scoped_lock lock(m_mutex);
			markUnprocessed(*fresh, handover); // what the old instance still got after the values above were marked
		}
		// An active instance reports its latency only once activated.
		applyInfo(old->active ? std::move(activeInfo) : std::move(info), true);
		if (!m_processing.load(std::memory_order_acquire))
			flushResync(*fresh);
		release(*old, failure() != Failure::None);
		// After the state: a change the old instance hadn't heard of yet reaches the plugin's listener.
		sendTrackInfo(*fresh);
		m_epoch.fetch_add(1, std::memory_order_acq_rel);
		return true;
	}

	bool RemotePlugin::reload(std::shared_ptr<HostConnection> host, std::string& error)
	{
		rt::assertNotRealtime("RemotePlugin::reload");
		std::unique_lock calls(m_callMutex);
		if (failure() == Failure::None)
		{
			error = "the plugin didn't fail";
			return false;
		}
		const std::shared_ptr<Binding> old = binding();
		const bool wasActive = old->active;
		auto fresh = std::make_shared<Binding>();
		fresh->host = std::move(host);
		PluginInfo info;
		bool ok = create(*fresh, info, error);
		// The state the engine saved last is what the plugin comes back with; parameter changes since then are
		// dropped, as the plugin's state has them. Without a saved state, the mirror's values go to the instance.
		const bool restoring = m_hasState;
		if (ok && restoring)
			ok = loadIn(*fresh, m_lastState, info, error);
		if (ok)
			ok = replayPorts(*fresh, info, error);
		// An inactive plugin gets the mode asked for last, as when it is activated.
		const ProcessMode mode = wasActive ? m_mode : m_wantedMode.load(std::memory_order_relaxed);
		if (ok && mode != ProcessMode::Realtime)
		{
			Writer writer;
			writer.u8(static_cast<uint8_t>(mode));
			const HostConnection::Reply reply = call(*fresh, Message::SetProcessMode, writer.data(), m_deadlines.job);
			ok = reply.ok;
			if (!ok)
				error = "cannot set the process mode: " + reply.error;
		}
		PluginInfo activeInfo;
		// Also one that failed before it was active, if activate() was asked for: it only recovered if that works.
		if (ok && (wasActive || m_wantedActive))
			ok = activateIn(*fresh, activeInfo, error);
		if (ok)
			ok = fetchRemoteControls(*fresh);
		if (!ok)
		{
			if (error.empty())
				error = "cannot read the plugin's remote controls";
			release(*fresh, false);
			return false;
		}

		if (!wasActive)
		{
			m_mode = mode;
			applyInfo(info, !restoring); // no block can run: its ports and parameter list may be others
		}
		{
			const std::scoped_lock lock(m_mutex);
			m_binding = fresh;
		}
		m_notifications.store(0, std::memory_order_relaxed);
		m_paramRescan.store(0, std::memory_order_relaxed);
		m_notePortRescan.store(0, std::memory_order_relaxed);
		m_guiResize.store(0, std::memory_order_relaxed);
		m_guiClosed.store(0, std::memory_order_relaxed);
		{
			const std::scoped_lock lock(m_mutex);
			m_keys.clear();
		}
		m_late = false;
		m_stopSent.store(false, std::memory_order_relaxed);
		if (fresh->active)
			applyInfo(std::move(activeInfo), !restoring);
		// The values the state lacks or, without one, all of the mirror's reach the plugin before its first block, so a
		// state saved until then has them. What doesn't get there goes with its first blocks.
		{
			const std::scoped_lock lock(m_mutex);
			for (const auto& [id, index] : m_paramIndex)
			{
				const auto value = m_lastUnprocessed.find(id);
				const bool lacking = restoring && value != m_lastUnprocessed.end();
				if (lacking)
					m_values[index] = value->second;
				m_dirty[index] = lacking || !restoring;
			}
			fresh->resync = true;
		}
		flushResync(*fresh);
		fresh->reloaded = true;
		if (fresh->active)
			publish(fresh.get()); // take over between two blocks
		release(*old, true);
		sendTrackInfo(*fresh);
		m_epoch.fetch_add(1, std::memory_order_acq_rel);
		// The engine doesn't know yet that a plugin that wasn't active is active now: a restart request makes its slot
		// go on with it (PluginSlot::activate). Outside m_callMutex, as in refresh.
		calls.unlock();
		if (!wasActive && fresh->active && m_host != nullptr)
			m_host->requestRestart();
		return true;
	}
}
