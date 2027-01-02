// SPDX-License-Identifier: GPL-3.0-or-later
#include "plugin/remote/protocol.h"

#include "platform/log.h"
#include "platform/text.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace gnubase::plugin::remote
{
	namespace
	{
		uint32_t nextPowerOfTwo(uint32_t value)
		{
			uint32_t result = 1;
			while (result < value)
				result <<= 1;
			return result;
		}

		void write(Writer& writer, const AudioPortInfo& port)
		{
			writer.u32(port.id);
			writer.string(port.name);
			writer.u32(port.channelCount);
			writer.u8(static_cast<uint8_t>(port.layout));
			writer.u64(port.speakers);
			writer.u32(port.flags);
		}

		void read(Reader& reader, AudioPortInfo& port)
		{
			port.id = reader.u32();
			port.name = reader.text();
			port.channelCount = reader.u32();
			port.layout = static_cast<ChannelLayout>(std::min<uint8_t>(reader.u8(), 4));
			port.speakers = reader.u64();
			port.flags = reader.u32();
		}

		void write(Writer& writer, const NotePortInfo& port)
		{
			writer.u32(port.id);
			writer.string(port.name);
			writer.u32(port.dialects);
			writer.u8(static_cast<uint8_t>(port.preferred));
		}

		void read(Reader& reader, NotePortInfo& port)
		{
			port.id = reader.u32();
			port.name = reader.text();
			port.dialects = reader.u32();
			const uint8_t preferred = reader.u8();
			port.preferred = static_cast<NotePortInfo::Dialect>(std::min<uint8_t>(preferred, 8));
		}

		void write(Writer& writer, const ParamInfo& param)
		{
			writer.u32(param.id);
			writer.u32(param.flags);
			writer.string(param.name);
			writer.string(param.module);
			writer.string(param.unit);
			writer.f64(param.minimum);
			writer.f64(param.maximum);
			writer.f64(param.defaultValue);
			writer.u32(param.stepCount);
		}

		void read(Reader& reader, ParamInfo& param)
		{
			param.id = reader.u32();
			param.flags = reader.u32();
			param.name = reader.text();
			param.module = reader.text();
			param.unit = reader.text();
			param.minimum = reader.f64();
			param.maximum = reader.f64();
			param.defaultValue = reader.f64();
			param.stepCount = reader.u32();
		}

		void writeStrings(Writer& writer, const std::vector<std::string>& strings)
		{
			writer.u32(static_cast<uint32_t>(strings.size()));
			for (const std::string& string : strings)
				writer.string(string);
		}

		std::vector<std::string> readTexts(Reader& reader)
		{
			std::vector<std::string> strings(reader.count(sizeof(uint32_t)));
			for (std::string& string : strings)
				string = reader.text();
			return strings;
		}

		void read(Reader& reader, Descriptor& descriptor)
		{
			descriptor.id = reader.text();
			descriptor.format = reader.text();
			descriptor.formatId = reader.text();
			descriptor.name = reader.text();
			descriptor.vendor = reader.text();
			descriptor.version = reader.text();
			descriptor.features = readTexts(reader);
			descriptor.doublePrecision = reader.u8() != 0;
		}

		// The bytes a record of PluginInfo takes at least: written with empty strings, so the size follows the layout.
		template <typename Record> size_t shortest()
		{
			Writer writer;
			write(writer, Record{});
			return writer.data().size();
		}

		// Whether the ports have no more channels than an audio connection has room for: each of them, and all of them
		// together.
		bool fitConnection(const std::vector<AudioPortInfo>& ports)
		{
			return channelsOf(ports) <= g_maxPluginChannels &&
				std::all_of(ports.begin(), ports.end(),
					[](const AudioPortInfo& port) { return port.channelCount <= g_maxPluginChannels; });
		}

		// Bytes per control ring message, PartHeader included: a multiple of 8, so parts stay aligned.
		uint32_t maxPart(const ipc::Connection& connection)
		{
			return ((connection.config().controlRingSize / 2) - static_cast<uint32_t>(sizeof(ipc::MessageHeader))) &
				~uint32_t{7};
		}

		bool isCoreEvent(const Event& event)
		{
			return event.space == g_coreEventSpace;
		}
	}

	ipc::Config audioConfig(uint32_t inputChannels, uint32_t outputChannels, uint32_t maxFrames)
	{
		ipc::Config config;
		config.maxChannels = std::clamp<uint32_t>(std::max(inputChannels, outputChannels), 1, g_maxPluginChannels);
		config.maxFrames = std::clamp<uint32_t>(maxFrames, 1, 65536);
		config.blockSlots = 2;
		// Two blocks in flight, each with its info or result, transport segments and events, and its sysex events'
		// bytes in messages of their own, padded to 8 bytes. Where the ring wraps, padding takes at most one message.
		constexpr size_t header = sizeof(ipc::MessageHeader);
		constexpr size_t perBlock = header + sizeof(ProcessInfo) + (g_maxPorts * sizeof(uint64_t)) +
			(g_maxTransportSegments * (header + sizeof(TransportSegment))) + (g_maxEvents * (header + sizeof(Event))) +
			g_maxSysexBytes + (g_maxEvents * (header + 7));
		config.eventRingSize = nextPowerOfTwo(static_cast<uint32_t>((2 * perBlock) + header + g_maxAudioMessage));
		config.controlRingSize = 256; // unused: control messages go over the host's control connection
		return config;
	}

	ipc::Config controlConfig()
	{
		ipc::Config config;
		config.maxChannels = 1;
		config.maxFrames = 1;
		config.blockSlots = 1;
		config.eventRingSize = 256;
		config.controlRingSize = 1 << 20;
		return config;
	}

	void Writer::string(std::string_view value)
	{
		bytes(value.data(), value.size());
	}

	void Writer::bytes(const void* data, size_t size)
	{
		u32(static_cast<uint32_t>(size));
		raw(data, size);
	}

	void Writer::raw(const void* data, size_t size)
	{
		if (size == 0)
			return;
		const auto* bytes = static_cast<const uint8_t*>(data);
		m_data.insert(m_data.end(), bytes, bytes + size);
	}

	bool Reader::raw(void* data, size_t size)
	{
		if (!m_ok || size > remaining())
		{
			m_ok = false;
			std::memset(data, 0, size);
			return false;
		}
		if (size > 0)
			std::memcpy(data, m_data + m_position, size);
		m_position += size;
		return true;
	}

	uint8_t Reader::u8()
	{
		uint8_t value = 0;
		raw(&value, sizeof(value));
		return value;
	}

	uint16_t Reader::u16()
	{
		uint16_t value = 0;
		raw(&value, sizeof(value));
		return value;
	}

	uint32_t Reader::u32()
	{
		uint32_t value = 0;
		raw(&value, sizeof(value));
		return value;
	}

	uint64_t Reader::u64()
	{
		uint64_t value = 0;
		raw(&value, sizeof(value));
		return value;
	}

	int64_t Reader::i64()
	{
		int64_t value = 0;
		raw(&value, sizeof(value));
		return value;
	}

	double Reader::f64()
	{
		double value = 0.0;
		raw(&value, sizeof(value));
		return value;
	}

	uint32_t Reader::count(size_t itemSize)
	{
		const uint32_t value = u32();
		if (!m_ok || (itemSize > 0 && value > remaining() / itemSize))
		{
			m_ok = false;
			return 0;
		}
		return value;
	}

	std::string Reader::string()
	{
		const uint32_t size = count(1);
		std::string value(size, '\0');
		raw(value.data(), size);
		return value;
	}

	std::string Reader::text(size_t maxBytes)
	{
		return gnubase::text::validUtf8(string(), maxBytes);
	}

	std::vector<uint8_t> Reader::bytes()
	{
		const uint32_t size = count(1);
		std::vector<uint8_t> value(size);
		raw(value.data(), size);
		return value;
	}

	PluginInfo describe(Plugin& plugin, bool active)
	{
		PluginInfo info;
		info.descriptor = plugin.descriptor();
		for (const std::string_view id :
			{AudioPorts::extensionId(), ConfigurableAudioPorts::extensionId(), AudioPortsActivation::extensionId(),
				NotePorts::extensionId(), NoteNames::extensionId(), Params::extensionId(), State::extensionId(),
				Presets::extensionId(), Latency::extensionId(), Tail::extensionId(), Render::extensionId(),
				KeySwitches::extensionId(), Voices::extensionId(), ContextMenu::extensionId(), MenuPopup::extensionId(),
				RemoteControls::extensionId(), Gui::extensionId(), TrackInfoListener::extensionId(),
				LowLatency::extensionId(), NoteExpressions::extensionId(), RandomAccess::extensionId()})
		{
			if (plugin.extension(id) != nullptr)
				info.extensions.emplace_back(id);
		}
		if (const auto* ports = extension<AudioPorts>(plugin))
		{
			for (const bool input : {true, false})
			{
				std::vector<AudioPortInfo>& list = input ? info.inputs : info.outputs;
				const uint32_t count = std::min(ports->audioPortCount(input), g_maxPorts);
				for (uint32_t i = 0; i < count; ++i)
				{
					AudioPortInfo port;
					if (ports->audioPortInfo(input, i, port))
						list.push_back(std::move(port));
				}
			}
		}
		if (const auto* ports = extension<NotePorts>(plugin))
		{
			for (const bool input : {true, false})
			{
				std::vector<NotePortInfo>& list = input ? info.noteInputs : info.noteOutputs;
				const uint32_t count = std::min(ports->notePortCount(input), g_maxNotePorts);
				for (uint32_t i = 0; i < count; ++i)
				{
					NotePortInfo port;
					if (ports->notePortInfo(input, i, port))
						list.push_back(std::move(port));
				}
			}
		}
		if (const auto* params = extension<Params>(plugin))
		{
			info.paramChangesInterpolated = params->paramChangesInterpolated();
			const uint32_t count = params->paramCount();
			for (uint32_t i = 0; i < count; ++i)
			{
				ParamInfo param;
				if (!params->paramInfo(i, param))
					continue;
				double value = param.defaultValue;
				params->paramValue(param.id, value);
				info.params.push_back(std::move(param));
				info.values.push_back(value);
			}
		}
		if (const auto* latency = extension<Latency>(plugin); latency != nullptr && active)
			info.latency = latency->latency();
		if (const auto* tail = extension<Tail>(plugin))
			info.tail = tail->tail();
		if (const auto* render = extension<Render>(plugin))
			info.hardRealtime = render->hasHardRealtimeRequirement();
		if (const auto* activation = extension<AudioPortsActivation>(plugin))
			info.audioPortsActivatable = activation->audioPortsActivatableWhileProcessing();
		if (const auto* voices = extension<Voices>(plugin); voices != nullptr && active)
			info.hasVoices = voices->voiceInfo(info.voices);
		if (const auto* low = extension<LowLatency>(plugin))
			info.lowLatency = low->lowLatency();
		return info;
	}

	void write(Writer& writer, const PluginInfo& info)
	{
		const Descriptor& descriptor = info.descriptor;
		writer.string(descriptor.id);
		writer.string(descriptor.format);
		writer.string(descriptor.formatId);
		writer.string(descriptor.name);
		writer.string(descriptor.vendor);
		writer.string(descriptor.version);
		writeStrings(writer, descriptor.features);
		writer.u8(descriptor.doublePrecision ? 1 : 0);
		writeStrings(writer, info.extensions);
		for (const std::vector<AudioPortInfo>* ports : {&info.inputs, &info.outputs})
		{
			writer.u32(static_cast<uint32_t>(ports->size()));
			for (const AudioPortInfo& port : *ports)
				write(writer, port);
		}
		for (const std::vector<NotePortInfo>* ports : {&info.noteInputs, &info.noteOutputs})
		{
			writer.u32(static_cast<uint32_t>(ports->size()));
			for (const NotePortInfo& port : *ports)
				write(writer, port);
		}
		writer.u32(static_cast<uint32_t>(info.params.size()));
		for (size_t i = 0; i < info.params.size(); ++i)
		{
			write(writer, info.params[i]);
			writer.f64(i < info.values.size() ? info.values[i] : info.params[i].defaultValue);
		}
		writer.u32(info.latency);
		writer.u32(info.tail);
		writer.u8(info.hardRealtime ? 1 : 0);
		writer.u8(info.audioPortsActivatable ? 1 : 0);
		writer.u8(info.hasVoices ? 1 : 0);
		writer.u8(info.paramChangesInterpolated ? 1 : 0);
		writer.u32(info.voices.voiceCount);
		writer.u32(info.voices.voiceCapacity);
		writer.u32(info.voices.flags);
		writer.u8(info.lowLatency ? 1 : 0);
	}

	bool read(Reader& reader, PluginInfo& info)
	{
		Descriptor& descriptor = info.descriptor;
		read(reader, descriptor);
		info.extensions = readTexts(reader);
		for (std::vector<AudioPortInfo>* ports : {&info.inputs, &info.outputs})
		{
			static const size_t portSize = shortest<AudioPortInfo>();
			const uint32_t count = reader.count(portSize);
			if (count > g_maxPorts)
				return false;
			ports->resize(count);
			for (AudioPortInfo& port : *ports)
				read(reader, port);
		}
		for (std::vector<NotePortInfo>* ports : {&info.noteInputs, &info.noteOutputs})
		{
			static const size_t portSize = shortest<NotePortInfo>();
			const uint32_t count = reader.count(portSize);
			if (count > g_maxNotePorts)
				return false;
			ports->resize(count);
			for (NotePortInfo& port : *ports)
				read(reader, port);
		}
		static const size_t paramSize = shortest<ParamInfo>() + sizeof(double); // and its value
		const uint32_t params = reader.count(paramSize);
		info.params.resize(params);
		info.values.resize(params);
		for (uint32_t i = 0; i < params; ++i)
		{
			read(reader, info.params[i]);
			info.values[i] = reader.f64();
		}
		info.latency = reader.u32();
		info.tail = reader.u32();
		info.hardRealtime = reader.u8() != 0;
		info.audioPortsActivatable = reader.u8() != 0;
		info.hasVoices = reader.u8() != 0;
		info.paramChangesInterpolated = reader.u8() != 0;
		info.voices.voiceCount = reader.u32();
		info.voices.voiceCapacity = reader.u32();
		info.voices.flags = reader.u32();
		info.lowLatency = reader.u8() != 0;
		if (!reader.ok())
			return false;
		// What the engine sizes memory by. A host process is not trusted to have checked it: the numbers are the
		// plugin's own, and a host that went wrong sends anything.
		if (!fitConnection(info.inputs) || !fitConnection(info.outputs))
		{
			logging::warning(
				"The plugin {} reports {} input and {} output channels, more than the {} a plugin can have",
				descriptor.id, channelsOf(info.inputs), channelsOf(info.outputs), g_maxPluginChannels);
			return false;
		}
		if (info.latency > g_maxPluginLatency)
		{
			logging::warning("The plugin {} reports a latency of {} samples, more than the {} a plugin can have",
				descriptor.id, info.latency, g_maxPluginLatency);
			return false;
		}
		return true;
	}

	uint64_t channelsOf(const std::vector<AudioPortInfo>& ports)
	{
		uint64_t channels = 0;
		for (const AudioPortInfo& port : ports)
			channels += port.channelCount; // 64 bits hold every sum of 32-bit counts
		return channels;
	}

	void write(Writer& writer, const std::vector<AudioPortRequest>& requests)
	{
		writer.u32(static_cast<uint32_t>(requests.size()));
		for (const AudioPortRequest& request : requests)
		{
			writer.u8(request.input ? 1 : 0);
			writer.u32(request.index);
			writer.u32(request.channelCount);
			writer.u8(static_cast<uint8_t>(request.layout));
			writer.u64(request.speakers);
		}
	}

	bool read(Reader& reader, std::vector<AudioPortRequest>& requests)
	{
		const uint32_t count =
			reader.count(sizeof(uint8_t) + (2 * sizeof(uint32_t)) + sizeof(uint8_t) + sizeof(uint64_t));
		// At most one request per port, inputs and outputs.
		if (count > 2 * g_maxPorts)
		{
			requests.clear();
			return false;
		}
		requests.resize(count);
		for (AudioPortRequest& request : requests)
		{
			request.input = reader.u8() != 0;
			request.index = reader.u32();
			request.channelCount = reader.u32();
			request.layout = static_cast<ChannelLayout>(std::min<uint8_t>(reader.u8(), 4));
			request.speakers = reader.u64();
		}
		return reader.ok();
	}

	void write(Writer& writer, const std::vector<MenuItem>& items)
	{
		writer.u32(static_cast<uint32_t>(items.size()));
		for (const MenuItem& item : items)
		{
			writer.u8(static_cast<uint8_t>(item.kind));
			writer.u32(item.action);
			writer.string(item.label);
			writer.u8(item.enabled ? 1 : 0);
			writer.u8(item.checked ? 1 : 0);
		}
	}

	bool read(Reader& reader, std::vector<MenuItem>& items)
	{
		const uint32_t count =
			reader.count(sizeof(uint8_t) + sizeof(uint32_t) + sizeof(uint32_t) + (2 * sizeof(uint8_t)));
		if (count > g_maxMenuItems)
			return false;
		items.resize(count);
		for (MenuItem& item : items)
		{
			item.kind = static_cast<MenuItem::Kind>(std::min<uint8_t>(reader.u8(), 3));
			item.action = reader.u32();
			item.label = reader.text(g_maxMenuLabel);
			item.enabled = reader.u8() != 0;
			item.checked = reader.u8() != 0;
		}
		return reader.ok();
	}

	bool validMenu(const std::vector<MenuItem>& items)
	{
		if (items.size() > g_maxMenuItems)
			return false;
		size_t open = 0;
		for (const MenuItem& item : items)
		{
			if (item.label.size() > g_maxMenuLabel || !text::isUtf8(item.label))
				return false;
			if (item.kind == MenuItem::Kind::BeginSubmenu)
				++open;
			else if (item.kind == MenuItem::Kind::EndSubmenu && open-- == 0)
				return false;
		}
		return open == 0;
	}

	void write(Writer& writer, const TrackInfo& info)
	{
		writer.string(info.name);
		writer.u32(info.color);
		writer.u32(info.channelCount);
		writer.u8(info.bus ? 1 : 0);
	}

	bool read(Reader& reader, TrackInfo& info)
	{
		info.name = reader.string();
		info.color = reader.u32();
		info.channelCount = reader.u32();
		info.bus = reader.u8() != 0;
		return reader.ok();
	}

	void write(Writer& writer, const PresetInfo& preset)
	{
		writer.string(preset.name);
		writer.string(preset.location);
		writer.string(preset.key);
		writer.string(preset.category);
		writer.u32(preset.flags);
	}

	bool read(Reader& reader, PresetInfo& preset)
	{
		preset.name = reader.text();
		preset.location = reader.string();
		preset.key = reader.string();
		preset.category = reader.text();
		preset.flags = reader.u32();
		return reader.ok();
	}

	void write(Writer& writer, const std::vector<RemoteControlsPage>& pages)
	{
		writer.u32(static_cast<uint32_t>(pages.size()));
		for (const RemoteControlsPage& page : pages)
		{
			writer.string(page.section);
			writer.string(page.name);
			writer.u32(page.pageId);
			writer.u8(page.forPreset ? 1 : 0);
			for (const uint32_t param : page.params)
				writer.u32(param);
		}
	}

	bool read(Reader& reader, std::vector<RemoteControlsPage>& pages)
	{
		const uint32_t count = reader.count((11 * sizeof(uint32_t)) + sizeof(uint8_t));
		if (count > g_maxRemoteControlsPages)
		{
			pages.clear();
			return false;
		}
		pages.resize(count);
		for (RemoteControlsPage& page : pages)
		{
			page.section = reader.text();
			page.name = reader.text();
			page.pageId = reader.u32();
			page.forPreset = reader.u8() != 0;
			for (uint32_t& param : page.params)
				param = reader.u32();
		}
		if (!reader.ok())
		{
			pages.clear();
			return false;
		}
		return true;
	}

	void write(Writer& writer, const std::vector<AudioSource>& sources)
	{
		writer.u32(static_cast<uint32_t>(sources.size()));
		for (const AudioSource& source : sources)
		{
			writer.string(source.id);
			writer.string(source.name);
			writer.string(source.path);
			writer.f64(source.sampleRate);
			writer.u32(source.channelCount);
			writer.u64(source.frames);
		}
	}

	bool read(Reader& reader, std::vector<AudioSource>& sources)
	{
		const uint32_t count = reader.count((4 * sizeof(uint32_t)) + sizeof(double) + sizeof(uint64_t));
		if (!reader.ok() || count == 0 || count > g_maxAudioSources)
			return false;
		sources.resize(count);
		for (AudioSource& source : sources)
		{
			source.id = reader.string();
			source.name = reader.string();
			source.path = reader.string();
			source.sampleRate = reader.f64();
			source.channelCount = reader.u32();
			source.frames = reader.u64();
			// Comparisons with a value that is no number are false.
			const bool valid = source.sampleRate >= 1.0 && source.sampleRate <= 10'000'000.0 &&
				source.channelCount >= 1 && source.channelCount <= 64;
			if (!reader.ok() || !valid)
				return false;
		}
		return true;
	}

	void write(Writer& writer, const MusicalContent& content)
	{
		writer.u32(static_cast<uint32_t>(content.tempo.size()));
		for (const MusicalTempoEntry& entry : content.tempo)
		{
			writer.f64(entry.seconds);
			writer.f64(entry.quarters);
		}
		writer.u32(static_cast<uint32_t>(content.bars.size()));
		for (const MusicalBarSignature& bar : content.bars)
		{
			writer.u32(static_cast<uint32_t>(bar.numerator));
			writer.u32(static_cast<uint32_t>(bar.denominator));
			writer.f64(bar.quarters);
		}
		writer.u32(static_cast<uint32_t>(content.keys.size()));
		for (const MusicalKeySignature& key : content.keys)
		{
			writer.u32(static_cast<uint32_t>(key.root));
			writer.raw(key.intervals.data(), key.intervals.size());
			writer.f64(key.quarters);
		}
		writer.u32(static_cast<uint32_t>(content.chords.size()));
		for (const MusicalChord& chord : content.chords)
		{
			writer.u32(static_cast<uint32_t>(chord.root));
			writer.u32(static_cast<uint32_t>(chord.bass));
			writer.raw(chord.intervals.data(), chord.intervals.size());
			writer.string(chord.name);
			writer.f64(chord.quarters);
		}
		writer.f64(content.concertPitch);
		writer.f64(content.startSeconds);
		writer.u32(static_cast<uint32_t>(content.places.size()));
		for (const double place : content.places)
			writer.f64(place);
	}

	bool read(Reader& reader, MusicalContent& content)
	{
		content = MusicalContent{};
		uint32_t count = reader.count(2 * sizeof(double));
		if (!reader.ok() || count > g_maxMusicalEntries)
			return false;
		content.tempo.resize(count);
		for (MusicalTempoEntry& entry : content.tempo)
		{
			entry.seconds = reader.f64();
			entry.quarters = reader.f64();
		}
		count = reader.count((2 * sizeof(uint32_t)) + sizeof(double));
		if (!reader.ok() || count > g_maxMusicalEntries)
			return false;
		content.bars.resize(count);
		for (MusicalBarSignature& bar : content.bars)
		{
			bar.numerator = static_cast<int32_t>(reader.u32());
			bar.denominator = static_cast<int32_t>(reader.u32());
			bar.quarters = reader.f64();
		}
		count = reader.count(sizeof(uint32_t) + 12 + sizeof(double));
		if (!reader.ok() || count > g_maxMusicalEntries)
			return false;
		content.keys.resize(count);
		for (MusicalKeySignature& key : content.keys)
		{
			key.root = static_cast<int32_t>(reader.u32());
			if (!reader.raw(key.intervals.data(), key.intervals.size()))
				return false;
			key.quarters = reader.f64();
		}
		count = reader.count((2 * sizeof(uint32_t)) + 12 + sizeof(uint32_t) + sizeof(double));
		if (!reader.ok() || count > g_maxMusicalEntries)
			return false;
		content.chords.resize(count);
		for (MusicalChord& chord : content.chords)
		{
			chord.root = static_cast<int32_t>(reader.u32());
			chord.bass = static_cast<int32_t>(reader.u32());
			if (!reader.raw(chord.intervals.data(), chord.intervals.size()))
				return false;
			chord.name = reader.string();
			chord.quarters = reader.f64();
		}
		content.concertPitch = static_cast<float>(reader.f64());
		content.startSeconds = reader.f64();
		count = reader.count(sizeof(double));
		if (!reader.ok() || count > g_maxAudioSources)
			return false;
		content.places.resize(count);
		for (double& place : content.places)
			place = reader.f64();
		return reader.ok() && content.concertPitch > 0.0f && std::isfinite(content.startSeconds) &&
			std::all_of(
				content.places.begin(), content.places.end(), [](double place) { return std::isfinite(place); });
	}

	void write(Writer& writer, const PlaybackRequest& request)
	{
		writer.u8(static_cast<uint8_t>(request.action));
		writer.f64(request.position);
		writer.f64(request.duration);
		writer.u8(request.enable ? 1 : 0);
	}

	bool read(Reader& reader, PlaybackRequest& request)
	{
		const uint8_t action = reader.u8();
		request.position = reader.f64();
		request.duration = reader.f64();
		request.enable = reader.u8() != 0;
		if (!reader.ok() || action > static_cast<uint8_t>(PlaybackAction::EnableCycle))
			return false;
		request.action = static_cast<PlaybackAction>(action);
		return std::isfinite(request.position) && std::isfinite(request.duration);
	}

	void write(Writer& writer, const WindowHandle& handle)
	{
		writer.u8(static_cast<uint8_t>(handle.api));
		writer.u64(handle.handle);
		writer.string(handle.exported);
	}

	bool read(Reader& reader, WindowHandle& handle)
	{
		const uint8_t api = reader.u8();
		if (!reader.ok() || api > static_cast<uint8_t>(WindowApi::Wayland))
			return false;
		handle.api = static_cast<WindowApi>(api);
		handle.handle = reader.u64();
		handle.exported = reader.string();
		return reader.ok();
	}

	void write(Writer& writer, const EventList& events)
	{
		writer.u32(static_cast<uint32_t>(events.size()));
		for (const Event& event : events)
		{
			writer.raw(&event, sizeof(event));
			if (isCoreEvent(event) && event.type == EventType::Sysex)
				writer.bytes(events.bytes(event), event.data[1]);
		}
	}

	bool read(Reader& reader, EventList& events)
	{
		const uint32_t count = reader.count(sizeof(Event));
		for (uint32_t i = 0; i < count; ++i)
		{
			Event event;
			if (!reader.raw(&event, sizeof(event)))
				return false;
			if (isCoreEvent(event) && event.type == EventType::Sysex)
			{
				const std::vector<uint8_t> bytes = reader.bytes();
				if (!reader.ok() ||
					!events.pushSysex(event.offset, event.port, bytes.data(), static_cast<uint32_t>(bytes.size())))
					return false;
			}
			else if ((isCoreEvent(event) &&
						 static_cast<uint8_t>(event.type) > static_cast<uint8_t>(EventType::Sysex)) ||
				!events.push(event))
			{
				return false; // events of other namespaces pass as they are
			}
		}
		return reader.ok();
	}

	MessageWriter::MessageWriter(ipc::Connection& connection, size_t maxMessage)
		: m_connection(&connection), m_maxMessage(maxMessage)
	{
	}

	SendResult MessageWriter::send(
		Message type, const ControlHeader& header, const std::vector<uint8_t>& body, std::chrono::nanoseconds timeout)
	{
		const size_t size = sizeof(header) + body.size();
		if (size > m_maxMessage)
			return SendResult::TooLarge;
		const uint32_t partSize = maxPart(*m_connection);
		const size_t payloadPerPart = partSize - sizeof(PartHeader);
		std::vector<uint8_t> part(std::min<size_t>(partSize, sizeof(PartHeader) + size));
		PartHeader partHeader;
		partHeader.message = m_nextMessage++;
		if (m_nextMessage == 0)
			m_nextMessage = 1;

		const auto deadline = std::chrono::steady_clock::now() + timeout;
		size_t sent = 0; // bytes of the ControlHeader and the body
		do
		{
			const size_t count = std::min(payloadPerPart, size - sent);
			const bool last = sent + count == size;
			// The part: its header, then the next bytes of the ControlHeader and the body.
			std::memcpy(part.data(), &partHeader, sizeof(partHeader));
			size_t at = sizeof(partHeader);
			size_t from = sent;
			if (from < sizeof(header))
			{
				const size_t headerBytes = std::min(sizeof(header) - from, count);
				std::memcpy(part.data() + at, reinterpret_cast<const uint8_t*>(&header) + from, headerBytes);
				at += headerBytes;
				from += headerBytes;
			}
			const size_t bodyBytes = sizeof(partHeader) + count - at;
			if (bodyBytes > 0)
				std::memcpy(part.data() + at, body.data() + (from - sizeof(header)), bodyBytes);

			const Message partType = last ? type : Message::Fragment;
			// The ring is full until the peer reads; the control path may wait for that.
			while (!m_connection->sendControl(static_cast<uint16_t>(partType), g_messageVersion, part.data(),
				static_cast<uint32_t>(sizeof(partHeader) + count)))
			{
				if (m_connection->peerState() == ipc::PeerState::Closed)
					return SendResult::Closed;
				if (std::chrono::steady_clock::now() >= deadline)
					return SendResult::Timeout;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			sent += count;
			++partHeader.index;
		} while (sent < size);
		return SendResult::Sent;
	}

	MessageReader::MessageReader(ipc::Connection& connection, size_t maxMessage)
		: m_connection(&connection), m_maxMessage(maxMessage), m_buffer(connection.config().controlRingSize / 2)
	{
	}

	ipc::ReadStatus MessageReader::read(ControlMessage& message)
	{
		if (m_corrupt)
			return ipc::ReadStatus::Corrupt;
		for (;;)
		{
			ipc::MessageHeader part;
			const ipc::ReadStatus status = m_connection->receiveControl(part, m_buffer.data(), m_buffer.size());
			if (status != ipc::ReadStatus::Ok)
			{
				m_corrupt = status == ipc::ReadStatus::Corrupt;
				return status;
			}
			if (part.size < sizeof(PartHeader))
			{
				m_corrupt = true;
				return ipc::ReadStatus::Corrupt;
			}
			PartHeader partHeader;
			std::memcpy(&partHeader, m_buffer.data(), sizeof(partHeader));
			if (partHeader.index == 0)
			{
				// A new message. The parts of one whose sender gave up are dropped.
				if (m_inMessage)
					m_droppedParts += m_nextIndex;
				m_inMessage = true;
				m_message = partHeader.message;
				m_nextIndex = 0;
				m_tooLarge = false;
				m_pending.clear();
			}
			else if (!m_inMessage || partHeader.message != m_message || partHeader.index != m_nextIndex)
			{
				// The rest of a message whose start was dropped.
				++m_droppedParts;
				continue;
			}
			++m_nextIndex;

			const auto* bytes = reinterpret_cast<const uint8_t*>(m_buffer.data()) + sizeof(partHeader);
			const size_t size = part.size - sizeof(partHeader);
			if (!m_tooLarge && m_pending.size() + size > m_maxMessage)
			{
				// Too large: only the ControlHeader is kept, so the receiver can answer it.
				m_tooLarge = true;
				m_pending.resize(std::min(m_pending.size(), sizeof(ControlHeader)));
			}
			if (!m_tooLarge)
				m_pending.insert(m_pending.end(), bytes, bytes + size);
			else if (m_pending.size() < sizeof(ControlHeader))
				m_pending.insert(
					m_pending.end(), bytes, bytes + std::min(size, sizeof(ControlHeader) - m_pending.size()));
			if (part.type == static_cast<uint16_t>(Message::Fragment))
				continue;

			m_inMessage = false;
			if (m_pending.size() < sizeof(ControlHeader))
			{
				m_corrupt = true;
				return ipc::ReadStatus::Corrupt;
			}
			message.type = static_cast<Message>(part.type);
			std::memcpy(&message.header, m_pending.data(), sizeof(message.header));
			message.tooLarge = m_tooLarge;
			if (m_tooLarge)
				message.body.clear();
			else
				message.body.assign(m_pending.begin() + sizeof(ControlHeader), m_pending.end());
			m_pending.clear();
			return ipc::ReadStatus::Ok;
		}
	}

	void writeScanResult(Writer& writer, const ScanResult& result)
	{
		writer.string(result.format);
		writer.u32(static_cast<uint32_t>(result.plugins.size()));
		for (const plugin::Descriptor& descriptor : result.plugins)
		{
			writer.string(descriptor.id);
			writer.string(descriptor.format);
			writer.string(descriptor.formatId);
			writer.string(descriptor.name);
			writer.string(descriptor.vendor);
			writer.string(descriptor.version);
			writer.u32(static_cast<uint32_t>(descriptor.features.size()));
			for (const std::string& feature : descriptor.features)
				writer.string(feature);
			writer.u8(descriptor.doublePrecision ? 1 : 0);
		}
	}

	bool readScanResult(Reader& reader, ScanResult& result)
	{
		result.format = reader.text();
		result.plugins.clear();
		// Six strings and the feature count, each at least its length prefix.
		const auto count = reader.count(7 * sizeof(uint32_t));
		result.plugins.resize(count);
		for (plugin::Descriptor& descriptor : result.plugins)
			read(reader, descriptor);
		return reader.ok();
	}
}
