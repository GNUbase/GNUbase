// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/recorder.h"

#include "engine/document/serialize.h"
#include "engine/media/backup.h"
#include "engine/midi/midivalues.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <exception>
#include <iterator>
#include <set>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		// How long the disk thread sleeps when it finds no chunk: while a track is armed or records, and otherwise,
		// when only MIDI input for the retrospective buffers can come (the MIDI chunks hold far longer than that).
		constexpr std::chrono::milliseconds g_idle{2};
		constexpr std::chrono::milliseconds g_standby{50};
		// The pre-recorded frames go to the files in pieces of this many.
		constexpr size_t g_historyPiece = 4096;
		// recording.changed goes out as the takes grow at most every this many frames, and when a take changes.
		constexpr time::Samples g_recordingUpdateFrames = 2048;
		// ... and as MIDI comes in at most this often, and less often the more events there are (announceMidi).
		constexpr std::chrono::milliseconds g_midiUpdate{40};
		// The chunks hold this many frames in all, at least g_minChunks of them: over a second at 48 kHz.
		constexpr uint32_t g_queuedFrames = 65536;
		constexpr uint32_t g_minChunks = 32;
		// MIDI chunks: one per block while MIDI tracks record or MIDI input comes, each with up to this many events.
		constexpr uint32_t g_midiChunks = 256;
		constexpr size_t g_eventsPerChunk = 256;
		// The SysEx that a retrospective buffer keeps, in bytes: some dumps of a synthesizer's whole memory.
		constexpr size_t g_retrospectiveBytes = size_t{4} << 20U;

		using EventType = graph::ProcessEvent::Type;

		// text cut to at most bytes between two UTF-8 characters, not in one (#580).
		std::string cut(const std::string& text, size_t bytes)
		{
			if (text.size() <= bytes)
				return text;
			while (bytes > 0 && (static_cast<unsigned char>(text[bytes]) & 0xc0) == 0x80)
				--bytes; // a continuation byte
			return text.substr(0, bytes);
		}

		// A track name as a file name: characters that some file system doesn't take become "_", and 200 bytes at
		// most leave room for a number and the extension in the 255 that file systems take.
		std::string fileName(const std::string& name)
		{
			std::string result = cut(name, 200);
			for (char& c : result)
				if (static_cast<unsigned char>(c) < 32 || std::string_view("<>:\"/\\|?*").find(c) != std::string::npos)
					c = '_';
			while (!result.empty() && (result.back() == '.' || result.back() == ' '))
				result.pop_back(); // Windows drops them
			if (result.empty())
				return "Audio";
			// Windows' device names, whatever the extension and the case, and spaces before it: "con.wav" is no file.
			const size_t stem = std::min(result.find('.'), result.size());
			std::string device = result.substr(0, stem);
			while (!device.empty() && device.back() == ' ')
				device.pop_back();
			std::transform(device.begin(), device.end(), device.begin(),
				[](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
			const bool numbered = device.size() == 4 &&
				(device.compare(0, 3, "COM") == 0 || device.compare(0, 3, "LPT") == 0) && device[3] >= '1' &&
				device[3] <= '9';
			if (numbered || device == "CON" || device == "PRN" || device == "AUX" || device == "NUL")
				result.insert(stem, "_");
			return result;
		}

		const char* extensionOf(AudioFormat format)
		{
			switch (format)
			{
			case AudioFormat::Aiff:
				return ".aif";
			case AudioFormat::Flac:
				return ".flac";
			default:
				return ".wav";
			}
		}

		// The local date and time now as the broadcast chunk takes them: yyyy-mm-dd and hh:mm:ss.
		std::pair<std::string, std::string> originationNow()
		{
			const std::time_t now = std::time(nullptr);
			std::tm local{};
#ifdef _WIN32
			localtime_s(&local, &now);
#else
			localtime_r(&now, &local);
#endif
			std::array<char, 16> date{};
			std::array<char, 16> time{};
			std::strftime(date.data(), date.size(), "%Y-%m-%d", &local);
			std::strftime(time.data(), time.size(), "%H:%M:%S", &local);
			return {date.data(), time.data()};
		}

		// Whether the event is a whole SysEx, as a part takes it (controller.add): one the recorder had no room for has
		// no bytes, and a MIDI insert may play anything.
		bool isSysex(const graph::ProcessEvent& event)
		{
			return event.data != nullptr && event.size >= 2 && event.data[0] == 0xF0 &&
				event.data[event.size - 1] == 0xF7 &&
				std::all_of(event.data + 1, event.data + event.size - 1, [](uint8_t byte) { return byte < 0x80; });
		}

		// The controller events for recording.changed: a SysEx without its data, which can be long.
		Json shownControllers(const Json& controllers)
		{
			Json shown = Json::array();
			for (const Json& controller : controllers)
			{
				if (!controller.contains("data"))
				{
					shown.push_back(controller);
					continue;
				}
				Json& item = shown.emplace_back(Json::object());
				for (const auto& [name, value] : controller.items())
					if (name != "data")
						item[name] = value;
			}
			return shown;
		}

		// What a sequencer gives the recorder in a block: its input, and what it overdubs (#1515).
		std::array<const graph::EventBuffer*, 2> inputsOf(MidiSequencer& sequencer) noexcept
		{
			return {&sequencer.input(), &sequencer.overdubbed()};
		}
	}

	BroadcastInfo broadcastNow(
		const std::string& description, const std::string& author, const std::string& reference, uint64_t timeReference)
	{
		BroadcastInfo info{cut(description, 256), cut(author, 32), cut(reference, 32), {}, {}, timeReference};
		std::tie(info.originationDate, info.originationTime) = originationNow();
		return info;
	}

	WriteOptions recordFormat(const Project& project)
	{
		WriteOptions options;
		const std::string& type = project.setup.recordFileType;
		if (type == "aiff")
			options.format = AudioFormat::Aiff;
		else if (type == "flac")
			options.format = AudioFormat::Flac;
		else
			options.format = AudioFormat::Wav;
		const std::string& depth = project.setup.recordBitDepth;
		if (depth == "int16")
			options.sampleFormat = SampleFormat::Int16;
		else if (depth == "int24")
			options.sampleFormat = SampleFormat::Int24;
		else if (depth == "int32")
			options.sampleFormat = SampleFormat::Int32;
		else if (depth == "float64")
			options.sampleFormat = SampleFormat::Float64;
		else
			options.sampleFormat = SampleFormat::Float32;
		options.sampleRate = project.sampleRate;
		if (type == "broadcastWav")
		{
			// The recorder adds the origination time and the first sample's project position, and the track name as the
			// description if it has none.
			BroadcastInfo broadcast;
			broadcast.originator = "GNUbase";
			broadcast.timeReference = static_cast<uint64_t>(std::llround(project.setup.startTime * project.sampleRate));
			options.broadcast = broadcast;
		}
		else if (options.format != AudioFormat::Flac)
		{
			options.text = FileText{}; // the same strings in a Wave or AIFF file's text chunks (p. 1615)
		}
		return options;
	}

	void MidiTakeBuilder::add(time::Samples position, const graph::ProcessEvent& event)
	{
		if (event.type == EventType::SysEx && !isSysex(event))
			return;
		m_last = std::max(m_last, position);
		const uint8_t channel = event.channel % 16U;
		if (event.type == EventType::NoteOn || event.type == EventType::NoteOff)
		{
			Sounding& sounding = m_sounding[(size_t{channel} * 128) + (event.key % 128U)];
			if (sounding.position >= 0)
				m_notes.push_back(noteJson((size_t{channel} * 128) + (event.key % 128U), position,
					event.type == EventType::NoteOff ? event.velocity : g_defaultReleaseVelocity));
			sounding.position = event.type == EventType::NoteOn ? position : -1;
			sounding.velocity = event.velocity;
			sounding.attributeType = event.type == EventType::NoteOn ? event.attributeType : 0;
			sounding.attributeData = event.type == EventType::NoteOn ? event.attributeData : 0;
			sounding.expressions = Json::array();
			return;
		}
		if (event.type == EventType::NoteExpression)
		{
			Sounding& sounding = m_sounding[(size_t{channel} * 128) + (event.key % 128U)];
			if (sounding.position >= 0 && event.parameter != MidiSequencer::g_latchReset &&
				isValidExpression(event.parameter))
				sounding.expressions.push_back({{"type", expressionTypeName(event.parameter)}, {"position", position},
					{"value", event.parameterValue}});
			return;
		}
		Controller controller;
		controller.channel = channel;
		controller.value = event.value;
		switch (event.type)
		{
		case EventType::Controller:
			controller.type = ControllerType::Control;
			controller.number = event.key % 128U;
			break;
		case EventType::PitchBend:
			controller.type = ControllerType::PitchBend;
			break;
		case EventType::ChannelPressure:
			controller.type = ControllerType::ChannelPressure;
			break;
		case EventType::PolyPressure:
			controller.type = ControllerType::PolyPressure;
			controller.number = event.key % 128U;
			break;
		case EventType::Program:
			controller.type = ControllerType::Program;
			controller.number = event.key % 128U;
			break;
		case EventType::SysEx:
			controller.type = ControllerType::SysEx;
			controller.data.assign(event.data, event.data + event.size);
			break;
		default: // parameter changes don't come from MIDI input
			return;
		}
		Json json = toJson(controller);
		json.erase("id");
		json["position"] = position;
		json["take"] = m_take;
		m_controllers.push_back(std::move(json));
	}

	Json MidiTakeBuilder::noteJson(size_t index, time::Samples end, uint16_t releaseVelocity) const
	{
		const Sounding& sounding = m_sounding[index];
		Json note = {{"position", sounding.position}, {"length", std::max<time::Samples>(end - sounding.position, 1)},
			{"pitch", index % 128}, {"velocity", sounding.velocity / g_maxVelocity},
			{"releaseVelocity", releaseVelocity / g_maxVelocity}, {"channel", index / 128}, {"take", m_take}};
		if (sounding.attributeType != 0)
			note["midi2Attribute"] = {{"type", sounding.attributeType}, {"data", sounding.attributeData}};
		if (!sounding.expressions.empty())
			note["expressions"] = sounding.expressions;
		return note;
	}

	Json MidiTakeBuilder::held(time::Samples position) const
	{
		Json notes = Json::array();
		for (size_t index = 0; index < m_sounding.size(); ++index)
			if (m_sounding[index].position >= 0)
			{
				notes.push_back(noteJson(index, position, g_defaultReleaseVelocity));
				notes.back()["held"] = true;
			}
		return notes;
	}

	void MidiTakeBuilder::overdub(time::Samples position, const graph::ProcessEvent& event)
	{
		m_last = std::max(m_last, position);
		Json point = {{"position", position}, {"take", m_take}};
		if (event.parameter != MidiSequencer::g_latchReset && isValidExpression(event.parameter))
		{
			point["type"] = expressionTypeName(event.parameter);
			point["value"] = event.parameterValue;
			if (event.key != MidiSequencer::g_anyKey)
				point["pitch"] = event.key;
		}
		m_overdubbed.push_back(std::move(point)); // without a type the latch buffer was reset
	}

	void MidiTakeBuilder::endNotes(time::Samples position)
	{
		graph::ProcessEvent off;
		off.type = EventType::NoteOff;
		off.velocity = g_defaultReleaseVelocity;
		for (size_t index = 0; index < m_sounding.size(); ++index)
			if (m_sounding[index].position >= 0)
			{
				off.channel = static_cast<uint8_t>(index / 128);
				off.key = static_cast<uint8_t>(index % 128);
				add(position, off);
			}
	}

	Recorder::Recorder(Notify notify, CreateWriter createWriter)
		: m_notify(std::move(notify)), m_createWriter(std::move(createWriter))
	{
		m_thread = std::thread([this] { run(); });
	}

	Recorder::~Recorder()
	{
		{
			std::unique_lock lock(m_mutex);
			m_wake.wait(lock, [this] { return !m_opening; });
			m_notify = nullptr; // the engine is going: the files stay, but nothing is added to the project
			try
			{
				if (m_midiRecording)
					endMidi();
				if (m_recording)
					end();
			}
			catch (...) // NOLINT(bugprone-empty-catch): out of memory while closing; the files stay as they are
			{
			}
			m_stopping = true;
		}
		m_wake.notify_all();
		m_thread.join();
	}

	void Recorder::prepare(int channels, uint32_t maxFrames)
	{
		rt::assertNotRealtime("engine::Recorder::prepare");
		std::unique_lock lock(m_mutex);
		m_wake.wait(lock, [this] { return !m_opening; }); // the chunks go away
		drain(true);                                      // what the audio thread sent before it stopped
		applySetups(m_latestSetup.load(std::memory_order_acquire));
		if (m_midiRecording)
			endMidi();
		if (m_recording)
			end();
		reportLost();
		m_channels = std::max(channels, 0);
		m_maxFrames = maxFrames;
		m_sending = false;
		m_receiving.store(false, std::memory_order_relaxed);
		m_midiSending = false;
		m_sent = 0;
		m_endSent = 0;
		m_handled = 0;
		m_discardedAt = -1;
		m_chunks.clear();
		m_midiChunks.clear();
		m_free.reset();
		m_midiFree.reset();
		m_filled.reset();
		m_sysex.release(m_sysex.written());
		m_graph = {};
		m_graphStride = 0;
		m_sendDelay = 0;
		m_inFlight.store(0, std::memory_order_relaxed);
		resetHistory();
		// The next device counts its frames from 0 again: what was kept so far is no input just before its recordings,
		// and its frames are counted on after it.
		for (auto& entry : m_retrospective)
		{
			entry.second.recorded = entry.second.events.size();
			entry.second.stoppedBefore = static_cast<size_t>(std::count_if(entry.second.events.begin(),
				entry.second.events.end(), [](const RetrospectiveEvent& kept) { return kept.position < 0; }));
			if (!entry.second.events.empty())
				m_frameBase = std::max(m_frameBase, entry.second.events.back().deviceFrame + 1);
		}
		if (maxFrames == 0)
			return;
		const uint32_t count = std::max(g_minChunks, g_queuedFrames / maxFrames);
		m_chunks.resize(count);
		m_midiChunks.resize(g_midiChunks);
		m_free = std::make_unique<rt::SpscQueue<Chunk*>>(count);
		m_midiFree = std::make_unique<rt::SpscQueue<Chunk*>>(g_midiChunks);
		m_filled = std::make_unique<rt::SpscQueue<Chunk*>>(count + g_midiChunks);
		for (Chunk& each : m_chunks)
		{
			each.samples.resize(static_cast<size_t>(maxFrames) * stride());
			m_free->tryPush(&each);
		}
		// The graph's fed audio, which send reads the record offset back: a power of two frames per channel, so that
		// the read wraps with a mask, and no channel that a track records is left without one.
		size_t graphStride = 1;
		while (graphStride < static_cast<size_t>(g_graphDelay + g_maxInputLatency) + maxFrames)
			graphStride <<= 1;
		m_graphStride = graphStride;
		m_sendDelay = 0;
		m_graph.assign(graphStride * stride(), 0.0f);
		for (Chunk& each : m_midiChunks)
		{
			each.midi = true;
			each.events.resize(g_eventsPerChunk);
			m_midiFree->tryPush(&each);
		}
		m_wake.notify_all(); // the disk thread polls from now on
	}

	void Recorder::setup(RecordSetup setup)
	{
		rt::assertNotRealtime("engine::Recorder::setup");
		// Numbered instead of applied here: the chunks sent before it still get the setup before, but the disk thread
		// can hold m_mutex for a while.
		const bool armed = !setup.tracks.empty();
		const bool midiArmed = !setup.midiTracks.empty();
		{
			const std::scoped_lock lock(m_setupMutex);
			m_setups.emplace_back(++m_setupCount, std::move(setup));
			m_latestSetup.store(m_setupCount, std::memory_order_release);
		}
		// After the number: the chunks that this arms get it.
		m_armed.store(armed, std::memory_order_release);
		m_midiArmed.store(midiArmed, std::memory_order_release);
		m_wake.notify_all(); // from its standby: the chunks come more often now
	}

	bool Recorder::busy() const
	{
		// The flags before the chunks: a recording's last chunk is counted before they go off.
		if (receiving() || sending() || m_midiSending.load(std::memory_order_acquire))
			return true;
		const uint64_t end = m_endSent.load(std::memory_order_acquire);
		return m_handled.load(std::memory_order_acquire) < end;
	}

	bool Recorder::waitForChunks(std::chrono::milliseconds timeout)
	{
		rt::assertNotRealtime("engine::Recorder::waitForChunks");
		if (!m_filled ||
			m_inFlight.load(std::memory_order_acquire) <= std::min(m_chunks.size(), m_midiChunks.size()) / 2)
			return true;
		m_wake.notify_all();
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (m_inFlight.load(std::memory_order_acquire) > 0)
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		return true;
	}

	void Recorder::applySetups(uint64_t number)
	{
		if (m_opening || number <= m_nextNumber)
			return;
		RecordSetup next;
		uint64_t nextNumber = 0;
		{
			const std::scoped_lock lock(m_setupMutex);
			for (; !m_setups.empty() && m_setups.front().first <= number; m_setups.pop_front())
			{
				nextNumber = m_setups.front().first;
				next = std::move(m_setups.front().second);
			}
		}
		if (nextNumber == 0)
			return;
		const int64_t preRecordFrames = m_next.preRecordFrames;
		m_next = std::move(next);
		m_nextNumber = nextNumber;
		for (auto latched = m_latched.begin(); latched != m_latched.end();)
			latched = m_next.latchBuffers.count(latched->first) != 0 ? std::next(latched) : m_latched.erase(latched);
		if (m_next.preRecordFrames != preRecordFrames || historyPorts() != m_historyPorts)
			resetHistory();
	}

	std::vector<int> Recorder::historyPorts() const
	{
		std::vector<int> ports;
		if (m_next.preRecordFrames > 0)
			for (const RecordTrack& track : m_next.tracks)
				for (const int port : track.ports)
					if (port >= 0 && static_cast<size_t>(port) < stride())
						ports.push_back(port);
		std::sort(ports.begin(), ports.end());
		ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
		return ports;
	}

	void Recorder::resetHistory()
	{
		m_historyPorts = historyPorts();
		m_historyFrames = 0;
		m_history = {}; // before the next one is allocated
		try
		{
			m_history.assign(static_cast<size_t>(m_next.preRecordFrames) * m_historyPorts.size(), 0.0f);
		}
		catch (const std::exception& error)
		{
			m_history = {};
			fail("not enough memory for the audio pre-record of " + std::to_string(m_next.preRecordFrames) +
				" frames: " + error.what());
		}
	}

	std::vector<RetrospectiveEvent> Recorder::retrospective(ObjectId channel)
	{
		rt::assertNotRealtime("engine::Recorder::retrospective");
		const std::scoped_lock lock(m_mutex);
		drain(false);
		const auto found = m_retrospective.find(channel);
		if (found == m_retrospective.end() || m_next.retrospective == 0) // then it keeps only the catch range
			return {};
		return {found->second.events.begin(), found->second.events.end()};
	}

	void Recorder::inserted(ObjectId channel, uint64_t deviceFrame)
	{
		rt::assertNotRealtime("engine::Recorder::inserted");
		const std::scoped_lock lock(m_mutex);
		if (const auto found = m_retrospective.find(channel); found != m_retrospective.end())
			found->second.inserted = deviceFrame;
	}

	void Recorder::clearRetrospective(ObjectId channel)
	{
		rt::assertNotRealtime("engine::Recorder::clearRetrospective");
		const std::scoped_lock lock(m_mutex);
		drain(false);
		if (channel == 0)
			m_retrospective.clear();
		else
			m_retrospective.erase(channel);
	}

	void Recorder::process(const audio::DeviceBlock& block, const PlayedPositions& played, int64_t offset,
		const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs, const float* const* graph,
		size_t graphSources, const std::bitset<g_graphChannels>& graphInputs,
		const std::array<uint32_t, g_graphChannels>* graphLatencies, int64_t midiLatency, int64_t inputDelay) noexcept
	{
		if (!m_filled)
			return;
		// The inputs and the graph's fed audio first, for the frames of every run, recorded or not: the chunks read
		// the feeds the send delay back, except for processed input-bus feeds, which already incurred the device
		// latency. These come late by their bus's own latency, so all is recorded the input delay later.
		m_graphInputs = graphInputs;
		if (graphLatencies != nullptr)
			m_graphLatencies = *graphLatencies;
		else
			m_graphLatencies.fill(0);
		m_inputDelay = std::clamp<int64_t>(inputDelay, 0, g_maxInputLatency);
		m_sendDelay = std::clamp<int64_t>(offset, 0, g_graphDelay) + m_inputDelay;
		offset += m_inputDelay;
		keep(block.position, block.frames, block.inputs, static_cast<size_t>(m_channels), 0);
		keep(block.position, block.frames, graph, std::min(graphSources, static_cast<size_t>(g_graphChannels)),
			static_cast<size_t>(m_channels));
		if (const int64_t discardedAt = played.discardedAt(); discardedAt != m_discardedAt)
		{
			// Re-Record threw the recording away: the disk thread ends it before anything of the next one comes.
			if (m_midiSending)
				m_midiSending = !sendMidi(block, played, sequencers, allInputs, 0, 0, -1, midiLatency, true);
			if (m_sending)
				m_sending = !send(block, 0, 0, -1, true);
			if (m_midiSending || m_sending)
			{
				if (m_armed.load(std::memory_order_acquire) &&
					played.recorderAt(static_cast<int64_t>(block.position) - offset) >= 0)
					m_dropped.fetch_add(block.frames, std::memory_order_relaxed);
				return; // no free chunk: at the next block
			}
			m_discardedAt = discardedAt;
		}
		processMidi(block, played, sequencers, allInputs,
			midiLatency); // first: a MIDI recording ends before the audio one it goes with
		// Disarmed after the transport stopped recording, the input still on its way goes into the take all the same.
		if (!m_armed.load(std::memory_order_acquire) &&
			(!m_sending || played.recorderAt(static_cast<int64_t>(block.position)) != -1))
		{
			// Disarmed while recording: the disk thread ends the recording on a chunk that isn't recorded.
			if (m_sending && send(block, 0, 0, -1))
				m_sending = false;
			m_receiving.store(m_sending, std::memory_order_release);
			return;
		}
		// Runs of frames that are recorded at consecutive positions, or not recorded, one chunk each.
		const auto deviceFrame = static_cast<int64_t>(block.position);
		// The input still on its way when a recording was thrown away belongs to it.
		const auto recordedAt = [&played, this](int64_t frame)
		{ return frame < m_discardedAt ? time::Samples{-1} : played.recorderAt(frame); };
		uint32_t start = 0;
		time::Samples first = recordedAt(deviceFrame - offset);
		for (uint32_t i = 1; i <= block.frames; ++i)
		{
			const time::Samples position = i < block.frames ? recordedAt(deviceFrame + i - offset) : -1;
			if (i < block.frames && (first < 0 ? position == first : position == first + (i - start)))
				continue;
			if (send(block, start, i - start, first))
				m_sending = first != -1; // punched out, the recording is still open
			else if (first >= 0)
				m_dropped.fetch_add(i - start, std::memory_order_relaxed);
			start = i;
			first = position;
		}
		// The next block's input goes on where this one's ended, the offset back.
		m_receiving.store(
			m_sending || played.recordedEnd() > deviceFrame + block.frames - offset, std::memory_order_release);
	}

	bool Recorder::send(const audio::DeviceBlock& block, uint32_t offset, uint32_t frames, time::Samples position,
		bool discard) noexcept
	{
		Chunk* chunk = nullptr;
		if (!m_free->tryPop(chunk))
			return false;
		chunk->deviceFrame = block.position + offset;
		chunk->position = position;
		chunk->frames = frames;
		chunk->setup = m_latestSetup.load(std::memory_order_relaxed); // at least the one that armed it (acquire)
		chunk->discard = discard;
		// The device's inputs the input delay back, and the graph's fed audio the record offset more, where the
		// transport played it, as the device's inputs come back there too; each feed less its own latency.
		const size_t channels = stride();
		const size_t mask = m_graphStride - 1;
		const auto inputs = static_cast<size_t>(m_channels);
		for (size_t c = 0; c < channels; ++c)
		{
			int64_t delay = m_inputDelay;
			if (c >= inputs)
				delay = (m_graphInputs.test(c - inputs) ? m_inputDelay : m_sendDelay) -
					static_cast<int64_t>(m_graphLatencies.at(c - inputs));
			const int64_t first = static_cast<int64_t>(chunk->deviceFrame) - std::max<int64_t>(delay, 0);
			const float* const ring = m_graph.data() + (c * m_graphStride);
			for (uint32_t i = 0; i < frames; ++i)
				chunk->samples[(i * channels) + c] = first + i < 0 ? 0.0f : ring[static_cast<size_t>(first + i) & mask];
		}
		m_inFlight.fetch_add(1, std::memory_order_relaxed);
		m_filled->tryPush(chunk); // there is room for every chunk
		++m_sent;
		if (position == -1 && m_sending.load(std::memory_order_relaxed))
			m_endSent.store(m_sent, std::memory_order_release);
		return true;
	}

	void Recorder::keep(
		uint64_t position, uint32_t frames, const float* const* audio, size_t channels, size_t first) noexcept
	{
		if (audio == nullptr || m_graphStride == 0)
			return;
		const size_t mask = m_graphStride - 1;
		for (size_t c = 0; c < channels; ++c)
		{
			// A source that is gone feeds silence, not what the ring held last.
			float* ring = m_graph.data() + ((first + c) * m_graphStride);
			for (uint32_t i = 0; i < frames; ++i)
				ring[(position + i) & mask] = audio[c] != nullptr ? audio[c][i] : 0.0f;
		}
	}

	void Recorder::processMidi(const audio::DeviceBlock& block, const PlayedPositions& played,
		const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs, int64_t midiLatency) noexcept
	{
		// Runs of frames recorded at consecutive positions, or not recorded, as for audio but without the record
		// offset: MIDI input belongs where the transport plays as it comes. A run is sent only for its input, where
		// the positions jump (a recording starts, a cycle lap) or where a recording ends: the disk thread counts
		// the frames in between, so a recording takes few chunks.
		const bool armed = m_midiArmed.load(std::memory_order_acquire);
		const auto deviceFrame = static_cast<int64_t>(block.position);
		const auto recordedAt = [&](uint32_t i)
		{ return armed ? played.recorderAt(deviceFrame + i) : time::Samples{-1}; };
		const auto hasInput = [&sequencers, &allInputs](uint32_t from, uint32_t to)
		{
			const auto within = [from, to](const graph::ProcessEvent& event)
			{ return event.offset >= from && event.offset < to; };
			for (const auto& entry : sequencers)
				for (const graph::EventBuffer* events : inputsOf(*entry.second))
					if (std::any_of(events->begin(), events->end(), within))
						return true;
			return std::any_of(allInputs.begin(), allInputs.end(), within);
		};
		uint32_t start = 0;
		time::Samples first = recordedAt(0);
		for (uint32_t i = 1; i <= block.frames; ++i)
		{
			const time::Samples position = i < block.frames ? recordedAt(i) : -1;
			if (i < block.frames && (first < 0 ? position == first : position == first + (i - start)))
				continue;
			const auto runFrame = static_cast<uint64_t>(deviceFrame) + start;
			const bool goesOn = first >= 0 && m_midiSending && first == m_midiNext && runFrame == m_midiNextFrame;
			// Not recorded: only where recording punches out or ends.
			const bool needed = first >= 0 ? !goesOn : m_midiSending && first != m_midiNext;
			if (needed || hasInput(start, i))
			{
				if (sendMidi(block, played, sequencers, allInputs, start, i - start, first, midiLatency))
				{
					m_midiSending = first != -1;
				}
				else if (needed)
				{
					// No free chunk for a start or an end: the next run tries again, as m_midiNext stays.
					start = i;
					first = position;
					continue;
				}
			}
			m_midiNext = first >= 0 ? first + (i - start) : first;
			m_midiNextFrame = runFrame + (i - start);
			start = i;
			first = position;
		}
	}

	bool Recorder::sendMidi(const audio::DeviceBlock& block, const PlayedPositions& played,
		const MidiTap::Sequencers& sequencers, const graph::EventBuffer& allInputs, uint32_t offset, uint32_t frames,
		time::Samples position, int64_t midiLatency, bool discard) noexcept
	{
		// Drum sounds auditioned in the drum editor (midi.inject drumSounds) play but are no MIDI input: neither
		// recorded nor kept for retrospective recording.
		const auto input = [offset, frames](const graph::ProcessEvent& event)
		{
			return event.offset >= offset && event.offset - offset < frames && event.type != EventType::Parameter &&
				!event.drumSound;
		};
		const auto untracked = static_cast<size_t>(std::count_if(allInputs.begin(), allInputs.end(), input));
		size_t count = untracked;
		for (const auto& entry : sequencers)
			for (const graph::EventBuffer* events : inputsOf(*entry.second))
				count += static_cast<size_t>(std::count_if(events->begin(), events->end(), input));
		// What one chunk can't hold goes on in the next ones, with the same frames: the disk thread takes them as one.
		size_t sent = 0;
		do
		{
			// The bytes of the last SysEx, here and in m_sysex: the tracks' inputs share those of all MIDI inputs, but
			// only within a chunk, as the disk thread releases them with it.
			const uint8_t* sysex = nullptr;
			const uint8_t* kept = nullptr;
			Chunk* chunk = nullptr;
			if (!m_midiFree->tryPop(chunk))
			{
				// What came in at all inputs is no track's: a retrospective buffer's only.
				if (position >= 0)
					m_droppedMidi.fetch_add(count - std::max(sent, untracked), std::memory_order_relaxed);
				return sent > 0;
			}
			chunk->deviceFrame = block.position + offset;
			chunk->position = position;
			chunk->frames = frames;
			chunk->midiLatency = midiLatency;
			chunk->ended = m_midiNextFrame;
			chunk->setup = m_latestSetup.load(std::memory_order_relaxed);
			chunk->discard = discard;
			chunk->eventCount = 0;
			chunk->stops = played.stops();
			size_t index = 0;
			const auto add = [&](ObjectId channel, const graph::EventBuffer& events, bool overdubbed = false)
			{
				for (const graph::ProcessEvent& event : events)
				{
					if (!input(event) || index++ < sent || chunk->eventCount == chunk->events.size())
						continue;
					MidiInput& item = chunk->events[chunk->eventCount++];
					item = {channel, event.offset - offset,
						played.at(static_cast<int64_t>(block.position + event.offset)), event,
						played.lapAt(static_cast<int64_t>(block.position + event.offset)), overdubbed};
					if (event.type != EventType::SysEx)
						continue;
					if (event.data != sysex)
						kept = m_sysex.write(event.data, event.size);
					sysex = event.data;
					item.event.data = kept;
					if (kept == nullptr && position >= 0 && channel != 0)
						m_droppedMidi.fetch_add(1, std::memory_order_relaxed);
				}
			};
			add(0, allInputs);
			for (const auto& [channel, sequencer] : sequencers)
			{
				add(channel, sequencer->input());
				add(channel, sequencer->overdubbed(), true);
			}
			sent += chunk->eventCount;
			chunk->sysexEnd = m_sysex.written();
			m_inFlight.fetch_add(1, std::memory_order_relaxed);
			m_filled->tryPush(chunk); // there is room for every chunk
			++m_sent;
			if (position == -1 && m_midiSending.load(std::memory_order_relaxed))
				m_endSent.store(m_sent, std::memory_order_release);
		} while (sent < count);
		return true;
	}

	void Recorder::run()
	{
		std::unique_lock lock(m_mutex);
		while (!m_stopping)
		{
			// ponytail: polls, since the audio thread can't wake it; a semaphore if 2 ms ever matters.
			const bool handled = drain(true);
			announceMidi();
			if (!m_sending.load(std::memory_order_acquire) && !m_midiSending.load(std::memory_order_acquire))
				reportLost();
			if (handled)
				continue;
			applySetups(m_latestSetup.load(std::memory_order_acquire)); // for the chunks to come
			if (!m_filled)
				m_wake.wait(lock); // no device: prepare and the destructor wake it
			else if (m_recording || m_midiRecording || m_armed.load(std::memory_order_relaxed) ||
				m_midiArmed.load(std::memory_order_relaxed))
				m_wake.wait_for(lock, g_idle);
			else
				m_wake.wait_for(lock, g_standby); // setup wakes it
		}
	}

	bool Recorder::drain(bool mayBegin)
	{
		if (m_opening || !m_filled)
			return false; // not prepared, or the chunks behind the one that starts a recording wait for its files
		bool handled = false;
		for (Chunk* const* next = m_filled->peek(); next != nullptr; next = m_filled->peek())
		{
			Chunk* chunk = *next;
			if (!mayBegin && !chunk->midi && chunk->position >= 0 && !m_recording)
				break; // starts a recording: the disk thread lists the folder and creates the files
			m_filled->tryPop(chunk);
			applySetups(chunk->setup);
			const bool recorded = m_recording || m_midiRecording;
			if (chunk->midi)
			{
				handleMidi(*chunk);
				m_sysex.release(chunk->sysexEnd);
				m_midiFree->tryPush(chunk);
			}
			else
			{
				handle(*chunk);
				m_free->tryPush(chunk);
			}
			if (recorded)
				reportLost(); // before busy() is false: whoever waits for the end hears of it first
			m_handled.fetch_add(1, std::memory_order_release);
			m_inFlight.fetch_sub(1, std::memory_order_release);
			handled = true;
		}
		return handled;
	}

	void Recorder::handle(const Chunk& chunk)
	{
		if (chunk.position < 0)
		{
			// A punch out that a cycle punches in again after keeps the recording open.
			if (m_recording && chunk.position == g_punchedOut)
				m_punchedOut = true;
			else if (m_recording)
				end(chunk.discard);
			keepHistory(chunk);
			return;
		}
		bool changed = false;
		const bool punchedOut = std::exchange(m_punchedOut, false);
		if (!m_recording)
		{
			begin(chunk);
			changed = true;
		}
		else if (const Take& take = m_takes.back(); punchedOut || chunk.position != take.position + take.length)
		{
			// Chunks the audio thread lost leave a gap in the device frames and the positions alike: silence there.
			// Otherwise playback jumped, at the end of a cycle lap or a locate: a new take.
			const time::Samples takeEnd = take.position + take.length;
			const auto gap = static_cast<time::Samples>(chunk.deviceFrame - m_deviceEnd);
			if (!punchedOut && chunk.position > takeEnd && chunk.position - takeEnd == gap &&
				chunk.deviceFrame > m_deviceEnd)
			{
				const std::vector<float> silence(static_cast<size_t>(gap) * stride(), 0.0f);
				write(silence.data(), static_cast<uint32_t>(gap));
				m_takes.back().length += gap;
			}
			else
			{
				m_cycled = m_cycled || startsLap(takeEnd, chunk.position);
				if (punchedOut) // a punch in again takes the pre-record as the one that started the recording did
					writeHistory(historyBefore(chunk));
				m_takes.push_back({chunk.position, m_written, 0});
			}
			changed = true;
		}
		write(chunk.samples.data(), chunk.frames);
		m_takes.back().length += chunk.frames;
		m_deviceEnd = chunk.deviceFrame + chunk.frames;
		announceRecording(changed);
	}

	Recorder::Unlocked::Unlocked(Recorder& recorder) : m_recorder(recorder)
	{
		m_recorder.m_opening = true;
		m_recorder.m_mutex.unlock();
	}

	Recorder::Unlocked::~Unlocked()
	{
		m_recorder.m_mutex.lock();
		m_recorder.m_opening = false;
		m_recorder.m_wake.notify_all();
	}

	void Recorder::begin(const Chunk& chunk)
	{
		m_current = m_next;
		m_recording = true;
		m_files.clear();
		m_takes.clear();
		m_cycled = false;
		m_punchedOut = false;
		m_written = 0;
		const size_t before = historyBefore(chunk);
		if (m_current.format.broadcast)
		{
			// The project start time plus the first frame's position, pre-recorded input included, not before midnight.
			BroadcastInfo& broadcast = *m_current.format.broadcast;
			const auto first = static_cast<time::Samples>(broadcast.timeReference) + chunk.position -
				static_cast<time::Samples>(before);
			broadcast.timeReference = static_cast<uint64_t>(std::max<time::Samples>(first, 0));
		}
		{
			// The folder and the files without the lock: the folder can hold thousands of recordings, and
			// retrospective() shouldn't wait for them. Meanwhile no chunk is handled and no setup applied (m_opening),
			// prepare and the destructor wait, and nothing else uses m_current, m_files or the pre-record history.
			const Unlocked unlocked(*this);
			// Without a folder it records no files, rather than into the working folder: the recording fails once.
			// A track whose own record folder can't take its file, such as on a drive that is gone, records into the
			// project's: what is played now can't be played again.
			constexpr const char* instead = "; the track records into the project's record folder";
			m_taken.clear();
			m_refused.clear();
			for (const RecordTrack& track : m_current.tracks)
				if (track.folder.empty() || !openFolder(track.folder, instead) ||
					!openFile(track, track.folder, instead))
					if (openFolder(m_current.folder, ""))
						openFile(track, m_current.folder, "");
		}

		writeHistory(before);
		m_takes.push_back({chunk.position, m_written, 0});
	}

	bool Recorder::openFolder(const fs::path& folder, const char* otherwise)
	{
		if (m_taken.count(folder) != 0)
			return true;
		if (!m_refused.insert(folder).second)
			return false;
		if (folder.empty())
		{
			fail("there is no folder to record into: save the project first");
			return false;
		}
		std::error_code error;
		fs::create_directories(folder, error);
		if (error || !fs::is_directory(folder, error))
		{
			fail("can't create the record folder " + folder.u8string() + ": " +
				(error ? error.message() : std::string("a file of that name is there")) + otherwise);
			return false;
		}
		m_refused.erase(folder);
		m_taken[folder] = takenNames(folder);
		return true;
	}

	bool Recorder::openFile(const RecordTrack& track, const fs::path& folder, const char* otherwise)
	{
		File file;
		try
		{
			file.path = createFreeFile(
				folder, fs::u8path(fileName(track.name) + extensionOf(m_current.format.format)), m_taken.at(folder))
							.u8string();
			WriteOptions options = m_current.format;
			options.channels = static_cast<int>(track.ports.size());
			if (const std::optional<BroadcastInfo> broadcast = options.broadcast)
				options.broadcast = broadcastNow(broadcast->description.empty() ? track.name : broadcast->description,
					broadcast->originator, broadcast->originatorReference, broadcast->timeReference);
			if (options.text && options.text->description.empty())
				options.text->description = track.name;
			file.track = track;
			file.folder = folder;
			file.writer = m_createWriter(file.path, options);
			file.options = options;
			file.media = m_nextMedia++;
			if (m_peaks != nullptr)
				file.peaks = m_peaks->record(file.media, file.path, options.channels, options.sampleRate);
			m_files.push_back(std::move(file));
			return true;
		}
		catch (const std::exception& error)
		{
			fail("can't record track " + track.name + ": " + error.what() + otherwise);
			file.writer.reset(); // closed first, as Windows removes no open file
			std::error_code ignored;
			if (!file.path.empty())
				fs::remove(fs::u8path(file.path), ignored);
			return false;
		}
	}

	size_t Recorder::historyBefore(const Chunk& chunk) const
	{
		return !m_history.empty() && m_historyEnd == chunk.deviceFrame ? m_historyFrames : 0;
	}

	void Recorder::writeHistory(size_t frames)
	{
		// The history holds the armed tracks' ports only: in pieces of all channels, as write takes them.
		const size_t ports = m_historyPorts.size();
		const size_t capacity = ports > 0 ? m_history.size() / ports : 0;
		const size_t channels = stride();
		std::vector<float> piece(std::min(frames, g_historyPiece) * channels, 0.0f);
		for (size_t done = 0; done < frames;)
		{
			const size_t count = std::min(frames - done, g_historyPiece);
			for (size_t i = 0; i < count; ++i)
			{
				const size_t index = (m_historyStart + done + i) % capacity;
				for (size_t k = 0; k < ports; ++k)
					piece[(i * channels) + static_cast<size_t>(m_historyPorts[k])] = m_history[(index * ports) + k];
			}
			write(piece.data(), static_cast<uint32_t>(count));
			done += count;
		}
		m_historyFrames = 0;
	}

	void Recorder::write(const float* samples, uint32_t frames)
	{
		const size_t channels = stride();
		for (size_t index = 0, count = m_files.size(); index < count; ++index) // not the files that a full one adds
		{
			File& file = m_files[index];
			if (file.end >= 0)
				continue;
			const std::vector<int>& ports = file.track.ports;
			m_trackSamples.assign(static_cast<size_t>(frames) * ports.size(), 0.0f);
			for (size_t c = 0; c < ports.size(); ++c)
				if (ports[c] >= 0 && static_cast<size_t>(ports[c]) < channels)
					for (size_t i = 0; i < frames; ++i)
						m_trackSamples[(i * ports.size()) + c] =
							samples[(i * channels) + static_cast<size_t>(ports[c])];
			try
			{
				file.writer->write(m_trackSamples.data(), frames);
				if (file.peaks)
					file.peaks->append(m_trackSamples.data(), frames);
			}
			catch (const AudioFileFull&)
			{
				// A Wave file without RF64 or an AIFF file at 4 GB goes on in the next file (Split Files, p. 1615).
				file.end = m_written;
				goOn(index, frames);
			}
			catch (const std::exception& error)
			{
				// The file ends there, and what it holds still lands (#580); the other tracks record on.
				fail("can't write " + file.path + ": " + error.what());
				file.end = m_written;
			}
		}
		m_written += frames;
	}

	void Recorder::goOn(size_t index, uint32_t frames)
	{
		// Once in 4 GB, so it creates the file with the lock held.
		File& full = m_files[index];
		File next;
		next.track = full.track;
		next.folder = full.folder;
		next.options = full.options;
		next.start = m_written;
		next.media = m_nextMedia++;
		if (next.options.broadcast)
			next.options.broadcast->timeReference += static_cast<uint64_t>(m_written - full.start);
		try
		{
			full.writer->close();
			if (full.peaks)
			{
				full.peaks->finish();
				full.peaks.reset();
			}
			next.path = createFreeFile(full.folder,
				fs::u8path(fileName(full.track.name) + extensionOf(m_current.format.format)), m_taken.at(full.folder))
							.u8string();
			next.writer = m_createWriter(next.path, next.options);
			next.writer->write(m_trackSamples.data(), frames);
			if (m_peaks != nullptr)
			{
				next.peaks = m_peaks->record(next.media, next.path, next.options.channels, next.options.sampleRate);
				next.peaks->append(m_trackSamples.data(), frames);
			}
		}
		catch (const std::exception& error)
		{
			fail("can't go on recording track " + full.track.name + " in a new file: " + error.what());
			// The empty or header-only file stays out of the record folder: closed first, as Windows removes no
			// open file (#2096).
			next.writer.reset();
			std::error_code ignored;
			if (!next.path.empty())
				fs::remove(fs::u8path(next.path), ignored);
			return;
		}
		m_files.push_back(std::move(next)); // full is no longer valid
	}

	void Recorder::end(bool discard)
	{
		m_recording = false;
		Json tracks = Json::array();
		for (File& file : m_files)
		{
			try
			{
				file.writer->close();
			}
			catch (const std::exception& error)
			{
				fail("can't write " + file.path + ": " + error.what());
				if (file.peaks)
				{
					file.peaks->finish();
					file.peaks.reset();
				}
				continue;
			}
			if (file.peaks)
			{
				file.peaks->finish();
				file.peaks.reset();
			}
			// The parts of the takes in this file.
			Json takes = Json::array();
			const time::Samples fileEnd = file.end < 0 ? m_written : file.end;
			for (const Take& take : m_takes)
			{
				const time::Samples from = std::max(take.offset, file.start);
				const time::Samples to = std::min(take.offset + take.length, fileEnd);
				if (to <= from)
					continue;
				takes.push_back({{"position", take.position + (from - take.offset)}, {"offset", from - file.start},
					{"length", to - from}});
				if (from > take.offset) // the track's previous file holds the take's start (#2102)
					takes.back()["continues"] = true;
			}
			if (discard)
				takes = Json::array();
			tracks.push_back({{"track", file.track.track}, {"path", file.path}, {"takes", std::move(takes)}});
		}
		m_files.clear();
		Json data = {{"project", m_current.project},
			{"mode", g_audioRecordModes.at(static_cast<size_t>(m_current.mode))}, {"cycle", m_cycled}};
		if (discard)
		{
			data["discarded"] = true;
			m_reportedDropped = m_dropped.load(std::memory_order_relaxed);
			m_pendingMidi = Json::array();
			m_pendingMidiCycled = false;
		}
		if (!m_pendingMidi.empty())
		{
			data["cycle"] = m_cycled || m_pendingMidiCycled;
			m_pendingMidiCycled = false;
			for (Json& track : m_pendingMidi)
				tracks.push_back(std::move(track));
			m_pendingMidi = Json::array();
			data["midiMode"] = g_midiRecordModes.at(static_cast<size_t>(m_pendingMidiSetup.midiMode));
			data["cycleMode"] = g_midiCycleRecordModes.at(static_cast<size_t>(m_pendingMidiSetup.midiCycleMode));
			data["snapToBars"] = m_pendingMidiSetup.snapToBars;
		}
		data["tracks"] = std::move(tracks);
		m_reported = -1;
		if (discard)
			announceMidi(true); // no recording.added follows
		else
			storeRecordingState(recordingJson()); // MIDI tracks may record on
		if (!data.at("tracks").empty() && m_notify)
			m_notify("recording.finished", data);
	}

	void Recorder::handleMidi(const Chunk& chunk)
	{
		// A take's offset is the device frame it started at: the audio thread leaves out the chunks in between that
		// have no input, so it reaches to where the next chunk starts, or at least past the last one.
		const auto frame = static_cast<time::Samples>(chunk.deviceFrame);
		if (m_midiRecording && !m_midiPunchedOut) // punched out, the take has ended
		{
			Take& take = m_midiTakes.back();
			if (chunk.position < 0 || chunk.position != take.position + (frame - take.offset))
				take.length = std::max(take.length, static_cast<time::Samples>(chunk.ended) - take.offset);
		}
		if (chunk.position < 0)
		{
			if (m_midiRecording && chunk.position != g_punchedOut)
			{
				endMidi(chunk.discard);
			}
			else if (m_midiRecording && !m_midiPunchedOut)
			{
				const Take& take = m_midiTakes.back();
				for (auto& [channel, builder] : m_midiBuilders)
					builder.endNotes(take.position + take.length + latencyShift(channel, take.latency));
				m_midiPunchedOut = true;
				m_midiChanged = true;
			}
			for (size_t i = 0; i < chunk.eventCount; ++i)
				if (chunk.events[i].overdubbed)
					latch(chunk.events[i]);
				else
					keepRetrospective(chunk.events[i], chunk);
			return;
		}
		const bool punchedOut = std::exchange(m_midiPunchedOut, false);
		if (!m_midiRecording)
		{
			beginMidi(chunk);
		}
		else if (const Take& take = m_midiTakes.back();
			punchedOut || chunk.position != take.position + (frame - take.offset))
		{
			// Playback jumped, at the end of a cycle lap or a locate: the notes that sound end with the take before.
			const time::Samples lapEnd = take.position + take.length;
			for (auto& [channel, builder] : m_midiBuilders)
				builder.endNotes(lapEnd + latencyShift(channel, take.latency));
			m_midiCycled = m_midiCycled || startsLap(lapEnd, chunk.position);
			// A take that got no frames is left out of recording.add, and nothing was recorded in it: the next one
			// takes its place, so the takes' indices stay those recording.add gets.
			if (take.length == 0)
				m_midiTakes.back() = {chunk.position, frame, 0, chunk.midiLatency};
			else
				m_midiTakes.push_back({chunk.position, frame, 0, chunk.midiLatency});
			for (auto& [channel, builder] : m_midiBuilders)
				builder.setTake(m_midiTakes.size() - 1);
			overdubLatched(chunk);
			if (punchedOut) // a punch in again takes the catch range as the one that started the recording did
				catchInput(chunk);
		}
		// A setup that changes while the take records moves the controllers it sends to an automation track, as the
		// audio thread's capture follows the new program: neither may keep sending one to the part while the other
		// writes the lane, or drop it from both.
		for (MidiRecordTrack& track : m_midiCurrent.midiTracks)
		{
			const auto next = std::find_if(m_next.midiTracks.begin(), m_next.midiTracks.end(),
				[&track](const MidiRecordTrack& candidate)
				{ return candidate.track == track.track && candidate.channel == track.channel; });
			if (next != m_next.midiTracks.end())
				track.controllersToAutomation = next->controllersToAutomation;
		}
		Take& take = m_midiTakes.back();
		take.length = std::max(take.length, frame + chunk.frames - take.offset);
		for (size_t i = 0; i < chunk.eventCount; ++i)
		{
			const MidiInput& input = chunk.events[i];
			const auto builder = m_midiBuilders.find(input.channel);
			const time::Samples position =
				chunk.position + input.offset + latencyShift(input.channel, chunk.midiLatency);
			if (input.overdubbed)
			{
				latch(input);
				// A reset is no MIDI input: the filter doesn't leave it out.
				if (builder != m_midiBuilders.end() &&
					(input.event.parameter == MidiSequencer::g_latchReset ||
						m_midiCurrent.midiFilter.passes(input.event)))
					builder->second.overdub(position, input.event);
				continue;
			}
			// A track that only monitors records only chord events, no part: its input stays retrospective too.
			// A track that overdubs note expression records nothing else either (reference manual p. 1307).
			const bool chordsOnly = std::any_of(m_midiCurrent.midiTracks.begin(), m_midiCurrent.midiTracks.end(),
				[&input](const MidiRecordTrack& track)
				{ return track.channel == input.channel && (track.chordsOnly || track.overdub); });
			// A controller whose record destination on conflict is an automation track goes there, not into the part.
			const auto recorded = std::find_if(m_midiCurrent.midiTracks.begin(), m_midiCurrent.midiTracks.end(),
				[&input](const MidiRecordTrack& track) { return track.channel == input.channel; });
			const bool toAutomation = recorded != m_midiCurrent.midiTracks.end() &&
				input.event.type == EventType::Controller &&
				recorded->controllersToAutomation.test(input.event.key % 128U);
			if (builder == m_midiBuilders.end() || chordsOnly)
				keepRetrospective(input, chunk);
			if (chordsOnly)
				if (const auto kept = m_retrospective.find(input.channel); kept != m_retrospective.end())
					kept->second.recorded = kept->second.events.size();
			if (builder != m_midiBuilders.end() && !toAutomation && m_midiCurrent.midiFilter.passes(input.event))
				builder->second.add(position, input.event);
		}
		m_midiChanged = true;
	}

	void Recorder::beginMidi(const Chunk& chunk)
	{
		m_midiCurrent = m_next;
		m_midiRecording = true;
		m_midiTakes.assign(1, {chunk.position, static_cast<time::Samples>(chunk.deviceFrame), 0, chunk.midiLatency});
		m_midiCycled = false;
		m_midiPunchedOut = false;
		m_midiBuilders.clear();
		for (const MidiRecordTrack& track : m_midiCurrent.midiTracks)
			m_midiBuilders[track.channel] = MidiTakeBuilder();
		catchInput(chunk);
		overdubLatched(chunk);
	}

	void Recorder::latch(const MidiInput& input)
	{
		if (input.event.parameter == MidiSequencer::g_latchReset)
			m_latched.erase(input.channel);
		else if (input.event.key == MidiSequencer::g_anyKey && m_next.latchBuffers.count(input.channel) != 0)
			m_latched[input.channel][input.event.parameter] = input.event;
	}

	void Recorder::overdubLatched(const Chunk& chunk)
	{
		// A cycle lap resets the buffers right where its take starts: that comes first.
		for (size_t i = 0; i < chunk.eventCount; ++i)
			if (const MidiInput& input = chunk.events[i];
				input.overdubbed && input.offset == 0 && input.event.parameter == MidiSequencer::g_latchReset)
				m_latched.erase(input.channel);
		for (const auto& [channel, values] : m_latched)
			if (const auto builder = m_midiBuilders.find(channel); builder != m_midiBuilders.end())
				for (const auto& entry : values)
					if (m_midiCurrent.midiFilter.passes(entry.second))
						builder->second.overdub(
							chunk.position + latencyShift(channel, chunk.midiLatency), entry.second);
	}

	void Recorder::catchInput(const Chunk& chunk)
	{
		// The catch range: input that came just before recording started or punched in again belongs there, unless it
		// came before or during an earlier recording of the track, whether that one took it or not. All that was kept
		// so far is before this: the next recording or punch in doesn't take it again.
		for (const MidiRecordTrack& track : m_midiCurrent.midiTracks)
		{
			const auto found = m_retrospective.find(track.channel);
			if (found == m_retrospective.end())
				continue;
			Retrospective& buffer = found->second;
			const uint64_t start = m_frameBase + chunk.deviceFrame;
			if (m_midiCurrent.catchFrames > 0)
				for (auto kept = buffer.events.begin() + static_cast<std::ptrdiff_t>(buffer.recorded);
					kept != buffer.events.end(); ++kept)
					if (kept->deviceFrame < start &&
						kept->deviceFrame + static_cast<uint64_t>(m_midiCurrent.catchFrames) >= start &&
						m_midiCurrent.midiFilter.passes(kept->event))
						// Controllers that go to an automation track are caught too: the audio thread only queues
						// them while the transport records, so the part keeps the input from before the start.
						m_midiBuilders[track.channel].add(
							chunk.position + latencyShift(track.channel, chunk.midiLatency), kept->input());
			buffer.recorded = buffer.events.size();
		}
	}

	void Recorder::endMidi(bool discard)
	{
		m_midiRecording = false;
		if (discard)
		{
			m_midiBuilders.clear();
			m_reportedDroppedMidi = m_droppedMidi.load(std::memory_order_relaxed);
			announceMidi(true); // no recording.added follows
			return;
		}
		const Take& last = m_midiTakes.back();
		Json tracks = Json::array();
		for (const MidiRecordTrack& track : m_midiCurrent.midiTracks)
		{
			MidiTakeBuilder& builder = m_midiBuilders[track.channel];
			builder.endNotes(last.position + last.length + latencyShift(track.channel, last.latency));
			if (track.overdub ? builder.overdubbed().empty() : builder.empty())
				continue;
			Json takes = Json::array();
			for (const Take& take : m_midiTakes)
				if (take.length > 0)
					takes.push_back({{"position", take.position + latencyShift(track.channel, take.latency)},
						{"length", take.length}});
			if (takes.empty())
				continue;
			if (track.overdub)
			{
				tracks.push_back({{"track", track.track}, {"takes", std::move(takes)},
					{"overdub", builder.overdubbed()}, {"latched", m_next.latchBuffers.count(track.channel) != 0}});
				continue;
			}
			tracks.push_back({{"track", track.track}, {"takes", std::move(takes)}, {"notes", builder.notes()},
				{"controllers", builder.controllers()}});
			if (track.chordsOnly)
				tracks.back()["chordsOnly"] = true;
			else if (track.part != 0 && m_midiCurrent.midiMode != MidiRecordMode::NewParts)
				tracks.back()["part"] = track.part;
		}
		m_midiBuilders.clear();
		if (tracks.empty())
		{
			announceMidi(true); // no recording.added follows
			return;
		}
		if (m_recording)
		{
			// The audio recording ends later, by the record offset: one recording.add for both.
			for (Json& track : tracks)
				m_pendingMidi.push_back(std::move(track));
			m_pendingMidiSetup = m_midiCurrent;
			m_pendingMidiCycled = m_pendingMidiCycled || m_midiCycled;
			announceMidi(true);
			return;
		}
		storeRecordingState(recordingJson());
		if (m_notify)
			m_notify("recording.finished",
				{{"project", m_midiCurrent.project},
					{"midiMode", g_midiRecordModes.at(static_cast<size_t>(m_midiCurrent.midiMode))},
					{"cycleMode", g_midiCycleRecordModes.at(static_cast<size_t>(m_midiCurrent.midiCycleMode))},
					{"snapToBars", m_midiCurrent.snapToBars}, {"cycle", m_midiCycled}, {"tracks", std::move(tracks)}});
	}

	bool Recorder::startsLap(time::Samples end, time::Samples start) const
	{
		// From the right locator to the left one, or from the punch out position to the punch in position.
		return m_next.cycleLeft >= 0 &&
			((start == m_next.cycleLeft && end == m_next.cycleRight) ||
				(start == m_next.punchIn && end == m_next.punchOut));
	}

	int64_t Recorder::latencyShift(ObjectId channel, int64_t latency) const noexcept
	{
		const auto found = m_next.midiLatencyCompensation.find(channel);
		return found != m_next.midiLatencyCompensation.end() && found->second ? latency : 0;
	}

	void Recorder::keepRetrospective(const MidiInput& input, const Chunk& chunk)
	{
		const uint64_t deviceFrame = chunk.deviceFrame;
		// With midi.retrospectiveEvents 0 it keeps only the catch range's input, which retrospective() doesn't return.
		const bool sysex = input.event.type == EventType::SysEx;
		if ((m_next.retrospective == 0 && m_next.catchFrames == 0) || (sysex && input.event.data == nullptr))
			return;
		Retrospective& buffer = m_retrospective[input.channel];
		const uint64_t frame = m_frameBase + deviceFrame + input.offset;
		if (buffer.inserted)
		{
			// Input after an insert leaves out what was inserted.
			const auto after = std::find_if(buffer.events.begin(), buffer.events.end(),
				[&buffer](const RetrospectiveEvent& kept) { return kept.deviceFrame > *buffer.inserted; });
			const auto count = static_cast<size_t>(after - buffer.events.begin());
			buffer.events.erase(buffer.events.begin(), after);
			buffer.recorded -= std::min(buffer.recorded, count);
			buffer.stoppedBefore = static_cast<size_t>(
				std::count_if(buffer.events.begin(), buffer.events.end(), [this](const RetrospectiveEvent& kept)
					{ return kept.position < 0 && kept.deviceFrame < m_frameBase; }));
			buffer.inserted.reset();
		}
		// Input after the buffer was inserted starts it afresh, and so does input in stop mode while it holds input in
		// stop mode, after a pause since the last input, from playback or not (reference manual p. 354).
		const auto stopped = [&buffer]
		{
			return std::any_of(buffer.events.begin(), buffer.events.end(),
				[](const RetrospectiveEvent& kept) { return kept.position < 0; });
		};
		if (input.played < 0 && !buffer.events.empty() &&
			frame > buffer.events.back().deviceFrame + static_cast<uint64_t>(m_next.pauseFrames) && stopped())
		{
			buffer.events.clear();
			buffer.recorded = 0;
			buffer.stoppedBefore = 0;
		}
		else if (input.played < 0 && buffer.stoppedBefore > 0)
		{
			// On the next device, input in stop mode leaves out the earlier devices' input in stop mode: the insert
			// places it by its frames, which leave out the time the old device ran. Input during playback stays, as
			// the insert places it where it played.
			const auto earlier = [this](const RetrospectiveEvent& kept)
			{ return kept.position < 0 && kept.deviceFrame < m_frameBase; };
			const auto recorded = buffer.events.begin() + static_cast<std::ptrdiff_t>(buffer.recorded);
			buffer.recorded -= static_cast<size_t>(std::count_if(buffer.events.begin(), recorded, earlier));
			buffer.events.erase(
				std::remove_if(buffer.events.begin(), buffer.events.end(), earlier), buffer.events.end());
			buffer.stoppedBefore = 0;
		}
		const int64_t shift = latencyShift(input.channel, chunk.midiLatency);
		time::Samples played = input.played;
		if (played >= 0)
			played += shift;
		PlayedLap lap = input.lap;
		if (shift != 0)
		{
			if (lap.left >= 0)
				lap.left += shift;
			if (lap.right >= 0)
				lap.right += shift;
			if (lap.stopped >= 0)
				lap.stopped += shift;
			if (lap.stoppedRight >= 0)
				lap.stoppedRight += shift;
		}
		// Passes without input in between, e.g. one played just to listen: the insert ends the input before where its
		// own pass stopped, or at that input if it is no longer known (#2157).
		const auto before = std::find_if(buffer.events.rbegin(), buffer.events.rend(),
			[](const RetrospectiveEvent& kept) { return kept.position >= 0; });
		if (input.played >= 0 && before != buffer.events.rend() && lap.pass > before->lap.pass + 1)
		{
			const PassStop& stop = chunk.stops[before->lap.pass % chunk.stops.size()];
			const bool known = stop.pass == before->lap.pass;
			lap.stopped = known ? stop.position + (stop.position >= 0 ? shift : 0) : -1;
			lap.stoppedLap = known ? stop.lap : before->lap.lap;
			lap.stoppedRight = known ? stop.right + (stop.right >= 0 ? shift : 0) : -1;
		}
		buffer.events.push_back({frame, played, input.event, lap, {}});
		size_t bytes = 0; // of all its SysEx
		if (sysex)
		{
			buffer.events.back().sysex.assign(input.event.data, input.event.data + input.event.size);
			for (const RetrospectiveEvent& kept : buffer.events)
				bytes += kept.sysex.size();
		}
		const auto full = [&]
		{
			if (bytes > g_retrospectiveBytes)
				return true;
			return m_next.retrospective > 0
				? buffer.events.size() > m_next.retrospective
				: buffer.events.front().deviceFrame + static_cast<uint64_t>(m_next.catchFrames) < frame;
		};
		while (full())
		{
			if (buffer.events.front().position < 0 && buffer.events.front().deviceFrame < m_frameBase &&
				buffer.stoppedBefore > 0)
				--buffer.stoppedBefore;
			bytes -= std::min(bytes, buffer.events.front().sysex.size());
			buffer.events.pop_front();
			if (buffer.recorded > 0)
				--buffer.recorded;
		}
	}

	void Recorder::keepHistory(const Chunk& chunk)
	{
		const size_t ports = m_historyPorts.size();
		const size_t capacity = ports > 0 ? m_history.size() / ports : 0;
		if (capacity == 0 || chunk.frames == 0)
			return;
		if (chunk.deviceFrame != m_historyEnd)
			m_historyFrames = 0; // frames are missing in between
		const size_t channels = stride();
		for (size_t i = 0; i < chunk.frames; ++i)
		{
			const size_t index = (m_historyStart + m_historyFrames) % capacity;
			for (size_t k = 0; k < ports; ++k)
				m_history[(index * ports) + k] = chunk.samples[(i * channels) + static_cast<size_t>(m_historyPorts[k])];
			if (m_historyFrames < capacity)
				++m_historyFrames;
			else
				m_historyStart = (m_historyStart + 1) % capacity;
		}
		m_historyEnd = chunk.deviceFrame + chunk.frames;
	}

	Json Recorder::state() const
	{
		const std::scoped_lock lock(m_stateMutex);
		return m_recordingState;
	}

	Json Recorder::recordingJson() const
	{
		Json tracks = Json::array();
		// The MIDI tracks: those that record, or that ended while the audio recording they go with runs on.
		if (m_midiRecording)
			for (const MidiRecordTrack& track : m_midiCurrent.midiTracks)
			{
				const auto builder = m_midiBuilders.find(track.channel);
				if (track.chordsOnly || track.overdub || builder == m_midiBuilders.end())
					continue; // it makes no part
				Json takes = Json::array();
				time::Samples end = 0;
				for (const Take& take : m_midiTakes)
				{
					const time::Samples position = take.position + latencyShift(track.channel, take.latency);
					end = position + take.length;
					takes.push_back({{"position", position}, {"length", take.length}});
				}
				Json notes = builder->second.notes();
				for (Json& note : builder->second.held(end))
					notes.push_back(std::move(note));
				tracks.push_back({{"track", track.track}, {"recording", !m_midiPunchedOut}, {"takes", std::move(takes)},
					{"notes", std::move(notes)}, {"controllers", shownControllers(builder->second.controllers())}});
			}
		else
			for (const Json& track : m_pendingMidi)
				if (!track.value("chordsOnly", false) && !track.contains("overdub"))
				{
					tracks.push_back(track);
					tracks.back()["controllers"] = shownControllers(track.at("controllers"));
					tracks.back()["recording"] = false;
				}
		for (const RecordTrack& track : m_current.tracks)
		{
			Json files = Json::array();
			for (const File& file : m_files)
			{
				if (file.track.track != track.track)
					continue;
				Json takes = Json::array();
				const time::Samples fileEnd = file.end < 0 ? m_written : file.end;
				for (const Take& take : m_takes)
				{
					const time::Samples from = std::max(take.offset, file.start);
					const time::Samples to = std::min(take.offset + take.length, fileEnd);
					if (to <= from)
						continue;
					Json item{{"position", take.position + (from - take.offset)}, {"offset", from - file.start},
						{"length", to - from}};
					if (from > take.offset)
						item["continues"] = true;
					takes.push_back(std::move(item));
				}
				if (takes.empty())
					continue;
				files.push_back({{"media", file.media}, {"path", file.path}, {"channels", file.options.channels},
					{"sampleRate", file.options.sampleRate}, {"takes", std::move(takes)}});
			}
			if (!files.empty())
				tracks.push_back({{"track", track.track}, {"files", std::move(files)}});
		}
		return {{"tracks", std::move(tracks)}};
	}

	void Recorder::announceRecording(bool force)
	{
		if (!m_recording || m_written <= 0)
			return;
		if (!force && m_reported >= 0 && m_written - m_reported < g_recordingUpdateFrames)
			return;
		m_reported = m_written;
		const Json state = recordingJson();
		storeRecordingState(state);
		if (m_notify && !state.at("tracks").empty())
			m_notify("recording.changed", state);
	}

	void Recorder::announceMidi(bool force)
	{
		// ponytail: tells every event so far each time, so it slows down as a take gets long; deltas if that matters.
		const auto now = std::chrono::steady_clock::now();
		if (!force)
		{
			if (!m_midiChanged || !m_midiRecording)
				return;
			size_t events = 0;
			for (const auto& [channel, builder] : m_midiBuilders)
				events += builder.notes().size() + builder.controllers().size();
			if (now - m_midiReported < g_midiUpdate + std::chrono::microseconds(20 * events))
				return;
		}
		m_midiReported = now;
		const Json state = recordingJson();
		storeRecordingState(state);
		if (m_notify)
			m_notify("recording.changed", state);
	}

	void Recorder::storeRecordingState(Json state)
	{
		m_midiChanged = false;
		const std::scoped_lock lock(m_stateMutex);
		m_recordingState = std::move(state);
	}

	void Recorder::fail(const std::string& reason)
	{
		logging::error("Recording: {}", reason);
		if (m_notify)
			m_notify("recording.failed", {{"reason", reason}});
	}

	void Recorder::reportLost()
	{
		const uint64_t dropped = m_dropped.load(std::memory_order_relaxed);
		const uint64_t droppedMidi = m_droppedMidi.load(std::memory_order_relaxed);
		if (m_recording || m_midiRecording || (dropped == m_reportedDropped && droppedMidi == m_reportedDroppedMidi))
			return;
		const uint64_t frames = dropped - std::exchange(m_reportedDropped, dropped);
		const uint64_t midiEvents = droppedMidi - std::exchange(m_reportedDroppedMidi, droppedMidi);
		const double seconds = static_cast<double>(frames) / m_next.format.sampleRate;
		logging::warning("Recording: the disk didn't keep up, so {} frames ({} s) of audio input and {} MIDI events "
						 "are missing",
			frames, seconds, midiEvents);
		if (m_notify)
			m_notify("recording.inputLost", {{"frames", frames}, {"seconds", seconds}, {"midiEvents", midiEvents}});
	}
}
