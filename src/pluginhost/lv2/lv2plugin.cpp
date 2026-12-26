// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/lv2/lv2plugin.h"

#include "platform/log.h"

#include <lv2/atom/util.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/midi/midi.h>
#include <lv2/parameters/parameters.h>
#include <lv2/patch/patch.h>
#include <lv2/port-groups/port-groups.h>
#include <lv2/port-props/port-props.h>
#include <lv2/presets/presets.h>
#include <lv2/resize-port/resize-port.h>
#include <lv2/state/state.h>
#include <lv2/time/time.h>
#include <lv2/units/units.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <thread>
#include <tuple>

namespace gnubase::pluginhost::lv2
{
	namespace
	{
		constexpr double g_defaultSampleRate = 48000.0; // of the instance that init() makes
		constexpr uint32_t g_defaultFrames = 4096;
		constexpr uint32_t g_minAtomBuffer = 32768; // bytes
		constexpr uint32_t g_positionBytes = 512;   // more than a time:Position takes
		constexpr size_t g_maxAtomOutputs = 16;

		// What a plugin may require of its host; some only say something about the plugin.
		constexpr std::array<std::string_view, 13> g_supportedFeatures{LV2_CORE__inPlaceBroken, LV2_CORE__isLive,
			LV2_CORE__hardRTCapable, LV2_BUF_SIZE__boundedBlockLength, LV2_STATE__loadDefaultState, LV2_URID__map,
			LV2_URID__unmap, LV2_OPTIONS__options, LV2_WORKER__schedule, LV2_LOG__log, LV2_STATE__mapPath,
			LV2_STATE__freePath, LV2_STATE__threadSafeRestore};

		// A parameter's id: the 32-bit FNV-1a hash of its port's symbol or its property's URI (docs/plugin-api.md).
		uint32_t hashOf(std::string_view text)
		{
			uint32_t hash = 2166136261U;
			for (const char c : text)
				hash = (hash ^ static_cast<uint8_t>(c)) * 16777619U;
			return hash;
		}

		// A double's bits and back, for an atomic that holds one.
		uint64_t bitsOf(double value) noexcept
		{
			uint64_t bits = 0;
			std::memcpy(&bits, &value, sizeof(bits));
			return bits;
		}
		double doubleOf(uint64_t bits) noexcept
		{
			double value = 0.0;
			std::memcpy(&value, &bits, sizeof(value));
			return value;
		}

		// A unit's symbol; empty for one that only has a format string.
		std::string unitOf(const Bundle& bundle, const LilvNode* unit)
		{
			if (unit == nullptr)
				return {};
			constexpr std::array<std::pair<std::string_view, const char*>, 15> known{{{LV2_UNITS__db, "dB"},
				{LV2_UNITS__hz, "Hz"}, {LV2_UNITS__khz, "kHz"}, {LV2_UNITS__mhz, "MHz"}, {LV2_UNITS__ms, "ms"},
				{LV2_UNITS__s, "s"}, {LV2_UNITS__min, "min"}, {LV2_UNITS__pc, "%"}, {LV2_UNITS__bpm, "BPM"},
				{LV2_UNITS__cent, "ct"}, {LV2_UNITS__semitone12TET, "st"}, {LV2_UNITS__oct, "oct"},
				{LV2_UNITS__degree, "\xC2\xB0"}, {LV2_UNITS__beat, "beats"}, {LV2_UNITS__bar, "bars"}}};
			const std::string uri = textOf(unit);
			for (const auto& [name, symbol] : known)
				if (uri == name)
					return symbol;
			return takeText(lilv_world_get(bundle.world(), unit, bundle.uri(LV2_UNITS__symbol).get(), nullptr));
		}

		float numberOf(const LilvNode* node, float fallback)
		{
			if (node == nullptr)
				return fallback;
			if (lilv_node_is_bool(node))
				return lilv_node_as_bool(node) ? 1.0f : 0.0f;
			if (!lilv_node_is_float(node) && !lilv_node_is_int(node))
				return fallback;
			const float value = lilv_node_as_float(node);
			return std::isfinite(value) ? value : fallback;
		}

		// A stepped parameter's step count, which a wide range would overflow.
		uint32_t stepCountOf(double minimum, double maximum)
		{
			return static_cast<uint32_t>(std::clamp(maximum - minimum, 0.0, 4294967295.0));
		}

		bool sameText(std::string_view a, std::string_view b)
		{
			return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y)
				{ return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
		}

		// Moves a position on by what plays in that many frames.
		void advance(plugin::Transport& transport, uint32_t frames, double sampleRate) noexcept
		{
			if ((transport.flags & plugin::Transport::Playing) == 0)
				return;
			transport.position += frames;
			transport.positionQuarters += frames * transport.tempo / (60.0 * sampleRate);
		}

		// Whether a plugin that heard `heard`, moved on to now, knows `now` already.
		bool sameTransport(const plugin::Transport& heard, const plugin::Transport& now) noexcept
		{
			return heard.flags == now.flags && heard.position == now.position && heard.tempo == now.tempo &&
				heard.bar == now.bar && heard.timeSignatureNumerator == now.timeSignatureNumerator &&
				heard.timeSignatureDenominator == now.timeSignatureDenominator;
		}

		// Whether an event of that many bytes still fits into the sequence that is being written.
		bool fits(const LV2_Atom_Forge& forge, uint32_t bytes) noexcept
		{
			return forge.size - forge.offset >= sizeof(LV2_Atom_Event) + lv2_atom_pad_size(bytes);
		}
	}

	std::pair<double, double> Lv2Plugin::typeRange(Property::Range range)
	{
		switch (range)
		{
		case Property::Range::Int:
			return {static_cast<double>(INT32_MIN), static_cast<double>(INT32_MAX)};
		case Property::Range::Long:
			return {static_cast<double>(INT64_MIN), static_cast<double>(INT64_MAX)};
		case Property::Range::Float:
			return {-static_cast<double>(FLT_MAX), static_cast<double>(FLT_MAX)};
		default:
			return {-DBL_MAX, DBL_MAX};
		}
	}

	struct Lv2Plugin::Types
	{
		LV2_URID chunk = Urids::instance().map(LV2_ATOM__Chunk);
		LV2_URID sequence = Urids::instance().map(LV2_ATOM__Sequence);
		LV2_URID floatType = Urids::instance().map(LV2_ATOM__Float);
		LV2_URID doubleType = Urids::instance().map(LV2_ATOM__Double);
		LV2_URID intType = Urids::instance().map(LV2_ATOM__Int);
		LV2_URID longType = Urids::instance().map(LV2_ATOM__Long);
		LV2_URID boolType = Urids::instance().map(LV2_ATOM__Bool);
		LV2_URID eventTransfer = Urids::instance().map(LV2_ATOM__eventTransfer);
		LV2_URID midiEvent = Urids::instance().map(LV2_MIDI__MidiEvent);
		LV2_URID position = Urids::instance().map(LV2_TIME__Position);
		LV2_URID bar = Urids::instance().map(LV2_TIME__bar);
		LV2_URID barBeat = Urids::instance().map(LV2_TIME__barBeat);
		LV2_URID beat = Urids::instance().map(LV2_TIME__beat);
		LV2_URID beatUnit = Urids::instance().map(LV2_TIME__beatUnit);
		LV2_URID beatsPerBar = Urids::instance().map(LV2_TIME__beatsPerBar);
		LV2_URID beatsPerMinute = Urids::instance().map(LV2_TIME__beatsPerMinute);
		LV2_URID frame = Urids::instance().map(LV2_TIME__frame);
		LV2_URID speed = Urids::instance().map(LV2_TIME__speed);
		LV2_URID logError = Urids::instance().map(LV2_LOG__Error);
		LV2_URID logWarning = Urids::instance().map(LV2_LOG__Warning);
		LV2_URID logNote = Urids::instance().map(LV2_LOG__Note);
		LV2_URID object = Urids::instance().map(LV2_ATOM__Object);
		LV2_URID urid = Urids::instance().map(LV2_ATOM__URID);
		LV2_URID path = Urids::instance().map(LV2_ATOM__Path);
		LV2_URID patchSet = Urids::instance().map(LV2_PATCH__Set);
		LV2_URID patchGet = Urids::instance().map(LV2_PATCH__Get);
		LV2_URID patchSubject = Urids::instance().map(LV2_PATCH__subject);
		LV2_URID patchProperty = Urids::instance().map(LV2_PATCH__property);
		LV2_URID patchValue = Urids::instance().map(LV2_PATCH__value);

		static const Types& instance()
		{
			static const Types types;
			return types;
		}
	};

	int Lv2Plugin::logText(LV2_Log_Handle handle, LV2_URID type, const char* format, va_list arguments)
	{
		// Plugins may trace on the audio thread too: no allocation here, and the logger is safe there.
		const auto& plugin = *static_cast<const Lv2Plugin*>(handle);
		std::array<char, 1024> text{};
		const int length = std::vsnprintf(text.data(), text.size(), format, arguments);
		std::string_view message(text.data());
		while (!message.empty() && message.back() == '\n')
			message.remove_suffix(1);
		logging::Level level = logging::Level::Debug;
		if (type == plugin.m_types.logError)
			level = logging::Level::Error;
		else if (type == plugin.m_types.logWarning)
			level = logging::Level::Warning;
		else if (type == plugin.m_types.logNote)
			level = logging::Level::Info;
		logging::write(level, "{}: {}", plugin.m_descriptor.name, message);
		return length;
	}

	// NOLINTNEXTLINE(modernize-avoid-variadic-functions): the signature is LV2's
	int Lv2Plugin::logFormat(LV2_Log_Handle handle, LV2_URID type, const char* format, ...)
	{
		va_list arguments;
		va_start(arguments, format);
		const int length = logText(handle, type, format, arguments);
		va_end(arguments);
		return length;
	}

	bool Lv2Plugin::Gate::tryEnter() noexcept
	{
		return !m_taken.exchange(true, std::memory_order_acquire);
	}

	void Lv2Plugin::Gate::enter() noexcept
	{
		while (!tryEnter())
			std::this_thread::sleep_for(std::chrono::microseconds(100));
	}

	// ---- Making the plugin ----

	bool Lv2Plugin::hasFeature(std::string_view uri)
	{
		return std::find(g_supportedFeatures.begin(), g_supportedFeatures.end(), uri) != g_supportedFeatures.end();
	}

	std::string Lv2Plugin::missingFeature(const LilvPlugin* plugin)
	{
		std::string missing;
		LilvNodes* const required = lilv_plugin_get_required_features(plugin);
		LILV_FOREACH(nodes, i, required)
		if (std::string uri = textOf(lilv_nodes_get(required, i)); missing.empty() && !hasFeature(uri))
			missing = std::move(uri);
		lilv_nodes_free(required);
		return missing;
	}

	Lv2Plugin::Lv2Plugin(
		std::shared_ptr<Bundle> bundle, const LilvPlugin* plugin, plugin::Descriptor descriptor, plugin::Host& host)
		: m_bundle(std::move(bundle)), m_plugin(plugin), m_descriptor(std::move(descriptor)), m_host(host),
		  m_types(Types::instance()), m_log{this, logFormat, logText}
	{
		readPorts();
		m_live = lilv_plugin_has_feature(m_plugin, m_bundle->uri(LV2_CORE__isLive).get());
		m_pluginUrid = Urids::instance().map(textOf(lilv_plugin_get_uri(m_plugin)).c_str());

		Urids& urids = Urids::instance();
		const auto option = [&urids](const char* key, const char* type, const auto& value)
		{
			return LV2_Options_Option{
				LV2_OPTIONS_INSTANCE, 0, urids.map(key), static_cast<uint32_t>(sizeof(value)), urids.map(type), &value};
		};
		m_options = {option(LV2_PARAMETERS__sampleRate, LV2_ATOM__Float, m_sampleRateOption),
			option(LV2_BUF_SIZE__minBlockLength, LV2_ATOM__Int, m_minFramesOption),
			option(LV2_BUF_SIZE__maxBlockLength, LV2_ATOM__Int, m_maxFramesOption),
			option(LV2_BUF_SIZE__nominalBlockLength, LV2_ATOM__Int, m_maxFramesOption),
			option(LV2_BUF_SIZE__sequenceSize, LV2_ATOM__Int, m_sequenceSizeOption),
			{LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr}};
		// The worker comes first, where restore() puts its own.
		m_featureList = {{LV2_WORKER__schedule, m_worker.feature()}, {LV2_URID__map, urids.mapFeature()},
			{LV2_URID__unmap, urids.unmapFeature()}, {LV2_OPTIONS__options, m_options.data()}, {LV2_LOG__log, &m_log},
			{LV2_BUF_SIZE__boundedBlockLength, nullptr}, {LV2_STATE__loadDefaultState, nullptr}};
		for (const LV2_Feature& feature : m_featureList)
			m_features.push_back(&feature);
		m_features.push_back(nullptr);
	}

	Lv2Plugin::~Lv2Plugin()
	{
		m_ui.guiDestroy();
		m_worker.attach(nullptr);
		if (m_active)
			deactivateInstance();
	}

	void Lv2Plugin::readPorts()
	{
		const Bundle& bundle = *m_bundle;
		const Node input = bundle.uri(LV2_CORE__InputPort);
		const Node audio = bundle.uri(LV2_CORE__AudioPort);
		const Node control = bundle.uri(LV2_CORE__ControlPort);
		const Node atom = bundle.uri(LV2_ATOM__AtomPort);
		const auto designated = [&](const char* designation) -> std::optional<uint32_t>
		{
			const LilvPort* const port =
				lilv_plugin_get_port_by_designation(m_plugin, input.get(), bundle.uri(designation).get());
			if (port == nullptr)
				return std::nullopt;
			return lilv_port_get_index(m_plugin, port);
		};
		if (lilv_plugin_has_latency(m_plugin))
			m_latencyPort = lilv_plugin_get_latency_port_index(m_plugin);
		m_freeWheelingPort = designated(LV2_CORE__freeWheeling);
		const std::optional<uint32_t> enabled = designated(LV2_CORE__enabled);

		for (uint32_t i = 0; i < lilv_plugin_get_num_ports(m_plugin); ++i)
		{
			const LilvPort* const lilvPort = lilv_plugin_get_port_by_index(m_plugin, i);
			Port& port = m_ports.emplace_back();
			port.input = lilv_port_is_a(m_plugin, lilvPort, input.get());
			port.symbol = textOf(lilv_port_get_symbol(m_plugin, lilvPort));
			if (lilv_port_is_a(m_plugin, lilvPort, audio.get()))
			{
				port.kind = Kind::Audio;
				addAudioPort(i, lilvPort);
			}
			else if (lilv_port_is_a(m_plugin, lilvPort, control.get()))
			{
				port.kind = Kind::Control;
				readControl(port, lilvPort);
				port.parameter = i != m_latencyPort && i != m_freeWheelingPort;
				if (port.parameter)
					addParameter(port, i, i == enabled);
			}
			else if (lilv_port_is_a(m_plugin, lilvPort, atom.get()))
			{
				port.kind = Kind::Atom;
				readAtomPort(port, i, lilvPort);
			}
		}
		std::sort(m_paramPorts.begin(), m_paramPorts.end());

		// The atom ports that carry patch: messages, where a plugin with patch: properties is set and read. The one
		// designated lv2:control when there is one, else the first of its direction.
		const Node controlDesignation = bundle.uri(LV2_CORE__control);
		const auto patchPort = [&](bool input) -> std::optional<uint32_t>
		{
			const LilvPort* const designated = lilv_plugin_get_port_by_designation(m_plugin,
				bundle.uri(input ? LV2_CORE__InputPort : LV2_CORE__OutputPort).get(), controlDesignation.get());
			if (designated != nullptr &&
				lilv_port_supports_event(m_plugin, designated, bundle.uri(LV2_PATCH__Message).get()))
				return lilv_port_get_index(m_plugin, designated);
			for (uint32_t i = 0; i < m_ports.size(); ++i)
				if (m_ports[i].kind == Kind::Atom && m_ports[i].input == input && m_ports[i].patch)
					return i;
			return std::nullopt;
		};
		m_patchIn = patchPort(true);
		m_patchOut = patchPort(false);
		readProperties();
		std::sort(m_paramProps.begin(), m_paramProps.end());

		for (std::vector<AudioPort>* ports : {&m_audioInputs, &m_audioOutputs})
		{
			// The main port comes first.
			std::stable_partition(ports->begin(), ports->end(),
				[](const AudioPort& port) { return (port.info.flags & plugin::AudioPortInfo::Main) != 0; });
			for (AudioPort& port : *ports)
			{
				port.info.channelCount = static_cast<uint32_t>(port.ports.size());
				if (port.info.channelCount == 1)
					port.info.layout = plugin::ChannelLayout::Mono;
				else if (port.info.channelCount == 2)
					port.info.layout = plugin::ChannelLayout::Stereo;
			}
		}
	}

	void Lv2Plugin::addParameter(Port& port, uint32_t index, bool enabled)
	{
		if (enabled)
		{
			port.inverted = true;
			port.info.name = "Bypass";
			port.info.unit.clear();
			port.info.minimum = 0.0;
			port.info.maximum = 1.0;
			port.info.defaultValue = port.info.defaultValue > 0.0 ? 0.0 : 1.0;
			port.info.stepCount = 1;
			port.info.flags = plugin::ParamInfo::Bypass | plugin::ParamInfo::Stepped | plugin::ParamInfo::Automatable;
		}
		// The next free id in the order of the ports, should two symbols have one hash.
		uint32_t id = hashOf(port.symbol);
		const auto taken = [this, &id]
		{
			return id == plugin::g_noParam ||
				std::any_of(
					m_paramPorts.begin(), m_paramPorts.end(), [id](const auto& entry) { return entry.first == id; });
		};
		while (taken())
			++id;
		port.info.id = id;
		m_params.push_back(index);
		m_paramPorts.emplace_back(id, index);
	}

	// ---- patch: properties (#3082) ----

	void Lv2Plugin::readProperties()
	{
		const Bundle& bundle = *m_bundle;
		const Node writable = bundle.uri(LV2_PATCH__writable);
		const Node readable = bundle.uri(LV2_PATCH__readable);
		std::vector<Node> found;
		const auto collect = [&](const Node& predicate, bool isWritable)
		{
			LilvNodes* const nodes = lilv_plugin_get_value(m_plugin, predicate.get());
			LILV_FOREACH(nodes, i, nodes)
			{
				const LilvNode* const node = lilv_nodes_get(nodes, i);
				if (!lilv_node_is_uri(node))
					continue;
				const std::string uri = textOf(node);
				if (std::any_of(
						found.begin(), found.end(), [&uri](const Node& other) { return textOf(other.get()) == uri; }))
					continue; // listed as both writable and readable
				found.push_back(Node(lilv_node_duplicate(node)));
				addProperty(found.back().get(), isWritable);
			}
			lilv_nodes_free(nodes);
		};
		collect(writable, true);
		collect(readable, false);
	}

	void Lv2Plugin::addProperty(const LilvNode* node, bool writable)
	{
		const Bundle& bundle = *m_bundle;
		LilvWorld* const world = bundle.world();
		// A writable property needs an atom input port to send patch:Set to; a read-only one an output port to read
		// the plugin's patch:Set from.
		if (writable && !m_patchIn.has_value())
		{
			logging::warning(
				"The LV2 plugin {} has the patch: property {}, but no atom port for patch:Message to set it",
				m_descriptor.formatId, textOf(node));
			return;
		}
		if (!writable && !m_patchOut.has_value())
			return;
		const std::string uri = textOf(node);
		const auto one = [&](const char* predicate)
		{ return Node(lilv_world_get(world, node, bundle.uri(predicate).get(), nullptr)); };
		Node label = one("http://www.w3.org/2000/01/rdf-schema#label");
		const Node range = one("http://www.w3.org/2000/01/rdf-schema#range");
		const std::string rangeUri = textOf(range.get());
		const bool isNumber = rangeUri == LV2_ATOM__Float || rangeUri == LV2_ATOM__Double ||
			rangeUri == LV2_ATOM__Int || rangeUri == LV2_ATOM__Long;
		if (!isNumber && rangeUri != LV2_ATOM__Bool && rangeUri != LV2_ATOM__Path)
		{
			logging::debug("The LV2 plugin {} has the patch: property {} of range {}, which isn't a number, a boolean "
						   "or a path",
				m_descriptor.formatId, uri, rangeUri);
			return;
		}
		Property& property = m_properties.emplace_back();
		property.writable = writable;
		if (rangeUri == LV2_ATOM__Float)
			property.range = Property::Range::Float;
		else if (rangeUri == LV2_ATOM__Double)
			property.range = Property::Range::Double;
		else if (rangeUri == LV2_ATOM__Int)
			property.range = Property::Range::Int;
		else if (rangeUri == LV2_ATOM__Long)
			property.range = Property::Range::Long;
		else if (rangeUri == LV2_ATOM__Bool)
			property.range = Property::Range::Bool;
		else
			property.range = Property::Range::Path;
		property.uri = uri;
		property.urid = Urids::instance().map(uri.c_str());
		plugin::ParamInfo& info = property.info;
		info.name = label ? takeText(label.release()) : uri;
		info.unit = unitOf(bundle, one(LV2_UNITS__unit).get());
		if (property.range == Property::Range::Path)
		{
			// A file: the value is the hash of the path, the text is the path (docs/plugin-api.md, ParamInfo::File).
			info.flags = plugin::ParamInfo::File;
			info.minimum = 0.0;
			info.maximum = 4294967295.0;
			info.defaultValue = 0.0;
			property.value = 0.0;
			property.shown.store(bitsOf(0.0), std::memory_order_relaxed);
		}
		else
		{
			const Node minimum = one(LV2_CORE__minimum);
			const Node maximum = one(LV2_CORE__maximum);
			const Node fallback = one(LV2_CORE__default);
			// Ranges that are multiples of the sample rate are those of 48 kHz at every rate, as for control ports.
			const double scale = lilv_world_ask(world, node, bundle.uri(LV2_CORE__portProperty).get(),
									 bundle.uri(LV2_CORE__sampleRate).get())
				? g_defaultSampleRate
				: 1.0;
			if (property.range == Property::Range::Bool)
			{
				info.minimum = 0.0;
				info.maximum = 1.0;
				info.defaultValue =
					fallback && lilv_node_is_bool(fallback.get()) && lilv_node_as_bool(fallback.get()) ? 1.0 : 0.0;
				info.flags |= plugin::ParamInfo::Stepped;
				info.stepCount = 1;
			}
			else
			{
				// A number the plugin gives no range for has its type's range: an integer's own, a wide one
				// otherwise, rather than 0 to 1.
				const auto [typeMin, typeMax] = typeRange(property.range);
				info.minimum = (minimum ? numberOf(minimum.get(), 0.0f) : typeMin) * scale;
				info.maximum = (maximum ? numberOf(maximum.get(), 1.0f) : typeMax) * scale;
				if (!std::isfinite(info.minimum) || !std::isfinite(info.maximum)) // a wide range scaled up
				{
					info.minimum = typeMin;
					info.maximum = typeMax;
				}
				if (!(info.maximum > info.minimum))
					info.maximum = info.minimum + 1.0;
				info.defaultValue = std::clamp(numberOf(fallback.get(), 0.0f) * scale, info.minimum, info.maximum);
				if (property.range == Property::Range::Int || property.range == Property::Range::Long)
				{
					info.flags |= plugin::ParamInfo::Stepped;
					info.stepCount = stepCountOf(info.minimum, info.maximum);
				}
			}
			property.value = info.defaultValue;
			property.shown.store(bitsOf(info.defaultValue), std::memory_order_relaxed);
		}
		// A file parameter is automatable too, so that parameter.list has it and parameter.set's text reaches it.
		if (writable)
			info.flags |= plugin::ParamInfo::Automatable;
		else
			info.flags |= plugin::ParamInfo::ReadOnly;
		// The next free id in the order of the properties, should two URIs have one hash, as for control ports.
		uint32_t id = hashOf(uri);
		const auto taken = [this, &id]
		{
			return id == plugin::g_noParam ||
				std::any_of(
					m_paramPorts.begin(), m_paramPorts.end(), [id](const auto& entry) { return entry.first == id; }) ||
				std::any_of(
					m_paramProps.begin(), m_paramProps.end(), [id](const auto& entry) { return entry.first == id; });
		};
		while (taken())
			++id;
		info.id = id;
		m_paramProps.emplace_back(id, static_cast<uint32_t>(m_properties.size() - 1));
	}

	void Lv2Plugin::readAtomPort(Port& port, uint32_t index, const LilvPort* lilvPort)
	{
		const Bundle& bundle = *m_bundle;
		port.midi = lilv_port_supports_event(m_plugin, lilvPort, bundle.uri(LV2_MIDI__MidiEvent).get());
		port.time = lilv_port_supports_event(m_plugin, lilvPort, bundle.uri(LV2_TIME__Position).get());
		port.patch = lilv_port_supports_event(m_plugin, lilvPort, bundle.uri(LV2_PATCH__Message).get());
		const Node size(lilv_port_get(m_plugin, lilvPort, bundle.uri(LV2_RESIZE_PORT__minimumSize).get()));
		const uint32_t bytes = size && lilv_node_is_int(size.get())
			? std::max(g_minAtomBuffer, static_cast<uint32_t>(std::max(lilv_node_as_int(size.get()), 0)))
			: g_minAtomBuffer;
		m_sequenceSizeOption = std::max(m_sequenceSizeOption, static_cast<int32_t>(bytes));
		port.buffer.resize((bytes / sizeof(uint64_t)) + 1);
		lv2_atom_forge_init(&port.forge, Urids::instance().mapFeature());
		if (!port.midi)
			return;
		std::vector<uint32_t>& ports = port.input ? m_midiInputs : m_midiOutputs;
		port.notePort = static_cast<int16_t>(ports.size());
		ports.push_back(index);
		if (port.input)
			port.converter.emplace(plugin::NotePortInfo::Midi);
	}

	void Lv2Plugin::addAudioPort(uint32_t index, const LilvPort* lilvPort)
	{
		const Bundle& bundle = *m_bundle;
		const bool input = m_ports[index].input;
		std::vector<AudioPort>& ports = input ? m_audioInputs : m_audioOutputs;
		const Node group(lilv_port_get(m_plugin, lilvPort, bundle.uri(LV2_PORT_GROUPS__group).get()));
		const bool sideChain =
			lilv_port_has_property(m_plugin, lilvPort, bundle.uri(LV2_CORE_PREFIX "isSideChain").get()) ||
			(group &&
				lilv_world_ask(bundle.world(), group.get(), bundle.uri(LV2_PORT_GROUPS__sideChainOf).get(), nullptr));

		// The ports of a group are one port. Those without one are too, by what they are for: the main signal's first
		// two and the side-chain's first two; what is left stays on its own, such as a drum sampler's single outputs.
		// `name` holds what they have in common; audioPortInfo gives the real one.
		std::string key = sideChain ? "side-chain" : "main";
		if (group)
			key = textOf(group.get());
		auto found =
			std::find_if(ports.begin(), ports.end(), [&key](const AudioPort& port) { return port.info.name == key; });
		if (!group && found != ports.end() && found->ports.size() == 2)
		{
			key = "port " + m_ports[index].symbol;
			found = ports.end();
		}
		if (found == ports.end())
		{
			AudioPort port;
			port.info.id = hashOf(m_ports[index].symbol);
			port.info.name = key;
			const Node main = takeNode(lilv_plugin_get_value(
				m_plugin, bundle.uri(input ? LV2_PORT_GROUPS__mainInput : LV2_PORT_GROUPS__mainOutput).get()));
			const bool hasMain = std::any_of(ports.begin(), ports.end(),
				[](const AudioPort& other) { return (other.info.flags & plugin::AudioPortInfo::Main) != 0; });
			if (main ? group && lilv_node_equals(main.get(), group.get()) : !sideChain && !hasMain)
				port.info.flags |= plugin::AudioPortInfo::Main;
			if (sideChain)
				port.info.flags |= plugin::AudioPortInfo::Optional;
			ports.push_back(std::move(port));
			found = std::prev(ports.end());
		}
		found->ports.push_back(index);
	}

	std::string Lv2Plugin::groupName(const LilvPort* lilvPort) const
	{
		const Bundle& bundle = *m_bundle;
		const Node group(lilv_port_get(m_plugin, lilvPort, bundle.uri(LV2_PORT_GROUPS__group).get()));
		if (!group)
			return {};
		return takeText(lilv_world_get(bundle.world(), group.get(), bundle.uri(LV2_CORE__name).get(), nullptr));
	}

	void Lv2Plugin::readControl(Port& port, const LilvPort* lilvPort) const
	{
		const Bundle& bundle = *m_bundle;
		const auto has = [&](const char* property)
		{ return lilv_port_has_property(m_plugin, lilvPort, bundle.uri(property).get()); };
		plugin::ParamInfo& info = port.info;
		info.name = takeText(lilv_port_get_name(m_plugin, lilvPort));
		info.module = groupName(lilvPort);
		info.unit = unitOf(bundle, Node(lilv_port_get(m_plugin, lilvPort, bundle.uri(LV2_UNITS__unit).get())).get());

		LilvNode* defaultNode = nullptr;
		LilvNode* minimumNode = nullptr;
		LilvNode* maximumNode = nullptr;
		lilv_port_get_range(m_plugin, lilvPort, &defaultNode, &minimumNode, &maximumNode);
		const Node fallback(defaultNode);
		const Node minimum(minimumNode);
		const Node maximum(maximumNode);
		// Ranges that are multiples of the sample rate are those of 48 kHz at every rate, so that automation stays.
		const double scale = has(LV2_CORE__sampleRate) ? g_defaultSampleRate : 1.0;
		// A number the plugin gives no range for has a wide one, and an integer the integer's own, rather than 0
		// to 1: a port's value is a float whatever its range says. A toggle stays 0 to 1.
		auto typeMin = -static_cast<double>(FLT_MAX);
		auto typeMax = static_cast<double>(FLT_MAX);
		if (has(LV2_CORE__toggled))
		{
			typeMin = 0.0;
			typeMax = 1.0;
		}
		else if (has(LV2_CORE__integer))
		{
			typeMin = static_cast<double>(INT32_MIN);
			typeMax = static_cast<double>(INT32_MAX);
		}
		info.minimum = (minimum ? numberOf(minimum.get(), 0.0f) : typeMin) * scale;
		info.maximum = (maximum ? numberOf(maximum.get(), 1.0f) : typeMax) * scale;
		if (!std::isfinite(info.minimum) || !std::isfinite(info.maximum)) // a wide range scaled up
		{
			info.minimum = typeMin;
			info.maximum = typeMax;
		}
		if (!(info.maximum > info.minimum))
			info.maximum = info.minimum + 1.0;
		info.defaultValue = std::clamp(numberOf(fallback.get(), 0.0f) * scale, info.minimum, info.maximum);
		port.value = static_cast<float>(info.defaultValue);
		port.shown = port.value;

		if (LilvScalePoints* const points = lilv_port_get_scale_points(m_plugin, lilvPort); points != nullptr)
		{
			LILV_FOREACH(scale_points, i, points)
			{
				const LilvScalePoint* const point = lilv_scale_points_get(points, i);
				port.scalePoints.emplace_back(
					numberOf(lilv_scale_point_get_value(point), 0.0f), textOf(lilv_scale_point_get_label(point)));
			}
			lilv_scale_points_free(points);
			std::sort(port.scalePoints.begin(), port.scalePoints.end());
		}
		const bool enumeration = has(LV2_CORE__enumeration) && !port.scalePoints.empty();
		const bool whole = std::all_of(port.scalePoints.begin(), port.scalePoints.end(),
			[](const auto& point) { return std::floor(point.first) == point.first; });
		if (has(LV2_CORE__toggled))
		{
			info.flags |= plugin::ParamInfo::Stepped;
			info.stepCount = 1;
		}
		else if (has(LV2_CORE__integer) || (enumeration && whole))
		{
			info.flags |= plugin::ParamInfo::Stepped;
			info.stepCount = stepCountOf(info.minimum, info.maximum);
			if (enumeration && port.scalePoints.size() == size_t{info.stepCount} + 1)
				info.flags |= plugin::ParamInfo::Enum;
		}
		if (!port.input)
			info.flags |= plugin::ParamInfo::ReadOnly;
		else if (!has(LV2_PORT_PROPS__notAutomatic))
			info.flags |= plugin::ParamInfo::Automatable;
		if (has(LV2_PORT_PROPS__notOnGUI))
			info.flags |= plugin::ParamInfo::Hidden;
	}

	bool Lv2Plugin::init()
	{
		m_hostParams = plugin::extension<plugin::HostParams>(m_host);
		m_hostLatency = plugin::extension<plugin::HostLatency>(m_host);
		m_ui.connect(m_host);
		if (!instantiate(g_defaultSampleRate, g_defaultFrames))
			return false;
		// A plugin with state:loadDefaultState has its first sound in the state that its bundle has for it.
		if (lilv_plugin_has_feature(m_plugin, m_bundle->uri(LV2_STATE__loadDefaultState).get()))
		{
			const Snapshot state(lilv_state_new_from_world(
									 m_bundle->world(), Urids::instance().mapFeature(), lilv_plugin_get_uri(m_plugin)),
				lilv_state_free);
			if (state)
				restore(state.get());
		}
		return true;
	}

	bool Lv2Plugin::instantiate(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRateOption = static_cast<float>(sampleRate);
		m_maxFramesOption = static_cast<int32_t>(maxFrames);
		m_worker.attach(nullptr);
		// lilv would unload it with the plugin's last instance.
		if (openLibrary(pathOf(lilv_plugin_get_library_uri(m_plugin))) == nullptr)
			return false;
		m_instance.reset(lilv_plugin_instantiate(m_plugin, sampleRate, m_features.data()));
		if (!m_instance)
		{
			logging::error("The LV2 plugin {} could not be made", m_descriptor.formatId);
			return false;
		}
		m_sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		m_silence.assign(maxFrames, 0.0f);
		m_scratch.assign(maxFrames, 0.0f);
		m_worker.attach(m_instance.get());
		connect();
		return true;
	}

	void Lv2Plugin::connect() noexcept
	{
		for (uint32_t i = 0; i < m_ports.size(); ++i)
		{
			Port& port = m_ports[i];
			void* to = port.input ? m_silence.data() : m_scratch.data();
			if (port.kind == Kind::Control)
				to = &port.value;
			else if (port.kind == Kind::Atom)
				to = port.buffer.data();
			lilv_instance_connect_port(m_instance.get(), i, to);
		}
	}

	void* Lv2Plugin::extension(std::string_view id)
	{
		if (id == plugin::Gui::extensionId())
			return m_ui.available() ? static_cast<plugin::Gui*>(&m_ui) : nullptr;
		if (id == plugin::NotePorts::extensionId() && m_midiInputs.empty() && m_midiOutputs.empty())
			return nullptr;
		return plugin::provide<plugin::AudioPorts, plugin::NotePorts, plugin::Params, plugin::State, plugin::Presets,
			plugin::Latency, plugin::Tail, plugin::Render, plugin::Timers>(this, id);
	}

	// ---- Ports ----

	uint32_t Lv2Plugin::audioPortCount(bool input) const
	{
		return static_cast<uint32_t>((input ? m_audioInputs : m_audioOutputs).size());
	}

	bool Lv2Plugin::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		const std::vector<AudioPort>& ports = input ? m_audioInputs : m_audioOutputs;
		if (index >= ports.size())
			return false;
		info = ports[index].info;
		const LilvPort* const first = lilv_plugin_get_port_by_index(m_plugin, ports[index].ports.front());
		info.name = groupName(first);
		if (info.name.empty())
			info.name = takeText(lilv_port_get_name(m_plugin, first));
		return true;
	}

	uint32_t Lv2Plugin::notePortCount(bool input) const
	{
		return static_cast<uint32_t>((input ? m_midiInputs : m_midiOutputs).size());
	}

	bool Lv2Plugin::notePortInfo(bool input, uint32_t index, plugin::NotePortInfo& info) const
	{
		const std::vector<uint32_t>& ports = input ? m_midiInputs : m_midiOutputs;
		if (index >= ports.size())
			return false;
		info.id = hashOf(m_ports[ports[index]].symbol);
		info.name = takeText(lilv_port_get_name(m_plugin, lilv_plugin_get_port_by_index(m_plugin, ports[index])));
		info.dialects = plugin::NotePortInfo::Midi;
		info.preferred = plugin::NotePortInfo::Midi;
		return true;
	}

	uint32_t Lv2Plugin::portIndex(std::string_view symbol) const
	{
		for (uint32_t i = 0; i < m_ports.size(); ++i)
			if (m_ports[i].symbol == symbol)
				return i;
		return LV2UI_INVALID_PORT_INDEX;
	}

	// ---- Parameters ----

	const Lv2Plugin::Port* Lv2Plugin::paramPort(uint32_t param) const noexcept
	{
		const auto found = std::lower_bound(m_paramPorts.begin(), m_paramPorts.end(), std::pair(param, uint32_t{0}));
		return found != m_paramPorts.end() && found->first == param ? &m_ports[found->second] : nullptr;
	}

	const Lv2Plugin::Property* Lv2Plugin::paramProperty(uint32_t param) const noexcept
	{
		const auto found = std::lower_bound(m_paramProps.begin(), m_paramProps.end(), std::pair(param, uint32_t{0}));
		return found != m_paramProps.end() && found->first == param ? &m_properties[found->second] : nullptr;
	}

	Lv2Plugin::Property* Lv2Plugin::propertyOf(uint32_t param) const noexcept
	{
		const auto found = std::lower_bound(m_paramProps.begin(), m_paramProps.end(), std::pair(param, uint32_t{0}));
		return found != m_paramProps.end() && found->first == param
			? const_cast<Property*>(&m_properties[found->second])
			: nullptr;
	}

	bool Lv2Plugin::paramInfo(uint32_t index, plugin::ParamInfo& info) const
	{
		if (index < m_params.size())
		{
			info = m_ports[m_params[index]].info;
			return true;
		}
		index -= static_cast<uint32_t>(m_params.size());
		if (index >= m_properties.size())
			return false;
		info = m_properties[index].info;
		return true;
	}

	double Lv2Plugin::shownValue(const Port& port, float value) noexcept
	{
		if (port.inverted)
			return value > 0.0f ? 0.0 : 1.0;
		return value;
	}

	bool Lv2Plugin::paramValue(uint32_t param, double& value) const
	{
		drainIncomingPaths(); // a path the plugin sent may be waiting
		if (const Port* const port = paramPort(param); port != nullptr)
		{
			value = shownValue(*port, port->shown.load(std::memory_order_relaxed));
			return true;
		}
		if (const Property* const property = paramProperty(param); property != nullptr)
		{
			value = doubleOf(property->shown.load(std::memory_order_relaxed));
			return true;
		}
		return false;
	}

	// A property's value as text: the path for a file, On/Off for a boolean, a number with its unit otherwise.
	bool Lv2Plugin::propertyText(const Property& property, double value, std::string& text)
	{
		if (property.range == Property::Range::Path)
		{
			char path[Property::g_maxPath];
			uint32_t size = 0;
			if (pathText(property, static_cast<uint32_t>(value), path, size))
			{
				text.assign(path, size);
				return true;
			}
			text = std::to_string(static_cast<uint64_t>(value));
			return true;
		}
		if (property.range == Property::Range::Bool)
		{
			text = value >= 0.5 ? "On" : "Off";
			return true;
		}
		int decimals = std::abs(value) < 100.0 ? 2 : 1;
		if (property.info.stepCount > 0)
			decimals = 0;
		std::array<char, 64> number{};
		std::snprintf(number.data(), number.size(), "%.*f", decimals, value);
		text = number.data();
		if (!property.info.unit.empty())
			text += " " + property.info.unit;
		return true;
	}

	bool Lv2Plugin::paramValueToText(uint32_t param, double value, std::string& text) const
	{
		drainIncomingPaths(); // a path the plugin sent may be waiting
		if (const Port* const port = paramPort(param); port != nullptr)
		{
			if (!port->inverted)
			{
				for (const auto& [at, label] : port->scalePoints)
					if (std::abs(at - value) <= std::abs(value) * 1e-6)
					{
						text = label;
						return true;
					}
			}
			if (port->info.stepCount == 1 && port->info.minimum == 0.0)
			{
				text = value >= 0.5 ? "On" : "Off";
				return true;
			}
			int decimals = std::abs(value) < 100.0 ? 2 : 1;
			if (port->info.stepCount > 0)
				decimals = 0;
			std::array<char, 64> number{};
			std::snprintf(number.data(), number.size(), "%.*f", decimals, value);
			text = number.data();
			if (!port->info.unit.empty())
				text += " " + port->info.unit;
			return true;
		}
		if (const Property* const property = paramProperty(param); property != nullptr)
			return propertyText(*property, value, text);
		return false;
	}

	bool Lv2Plugin::paramTextToValue(uint32_t param, std::string_view text, double& value) const
	{
		drainIncomingPaths(); // a path the plugin sent may be waiting
		if (const Port* const port = paramPort(param); port != nullptr)
		{
			if (!port->inverted)
			{
				for (const auto& [at, label] : port->scalePoints)
					if (sameText(label, text))
					{
						value = at;
						return true;
					}
			}
			if (port->info.stepCount == 1 && (sameText(text, "on") || sameText(text, "off")))
			{
				value = sameText(text, "on") ? port->info.maximum : port->info.minimum;
				return true;
			}
			const std::string number(text);
			char* end = nullptr;
			const double parsed = std::strtod(number.c_str(), &end);
			if (end == number.c_str() || !std::isfinite(parsed))
				return false;
			value = std::clamp(parsed, port->info.minimum, port->info.maximum);
			return true;
		}
		if (Property* const property = propertyOf(param); property != nullptr)
		{
			if (property->range == Property::Range::Path)
			{
				// A file: the text is its path, the value the hash of the path that the parameter carries.
				if (text.empty() || text.size() >= Property::g_maxPath)
					return false;
				value = static_cast<double>(hashOf(text));
				rememberPath(*property, static_cast<uint32_t>(value), text);
				return true;
			}
			if (property->range == Property::Range::Bool && (sameText(text, "on") || sameText(text, "off")))
			{
				value = sameText(text, "on") ? 1.0 : 0.0;
				return true;
			}
			const std::string number(text);
			char* end = nullptr;
			const double parsed = std::strtod(number.c_str(), &end);
			if (end == number.c_str() || !std::isfinite(parsed))
				return false;
			value = std::clamp(parsed, property->info.minimum, property->info.maximum);
			return true;
		}
		return false;
	}

	void Lv2Plugin::setPort(Port& port, double value) noexcept
	{
		if (!std::isfinite(value))
			return;
		if (port.inverted)
			port.value = value >= 0.5 ? 0.0f : 1.0f;
		else
			port.value = static_cast<float>(std::clamp(value, port.info.minimum, port.info.maximum));
		port.shown.store(port.value, std::memory_order_relaxed);
	}

	void Lv2Plugin::setProperty(Property& property, double value) noexcept
	{
		if (!std::isfinite(value))
			return;
		if (property.range != Property::Range::Path)
			value = std::clamp(value, property.info.minimum, property.info.maximum);
		property.value = value;
		property.shown.store(bitsOf(value), std::memory_order_relaxed);
	}

	// [main] Adds a path to the property's list, which only grows while the plugin lives. The main thread owns the
	// nodes, and the head is published with a release store, so the audio thread that walks the list with acquire
	// loads sees each node whole.
	void Lv2Plugin::rememberPath(Property& property, uint32_t hash, std::string_view path) noexcept
	{
		if (path.empty() || path.size() >= Property::g_maxPath)
			return;
		if (pathKnown(property, hash))
			return; // already there
		try
		{
			auto node = std::make_unique<Property::PathNode>();
			node->next = property.pathHead.load(std::memory_order_relaxed);
			node->hash = hash;
			node->path.assign(path);
			property.pathNodes.push_back(std::move(node));
			property.pathHead.store(property.pathNodes.back().get(), std::memory_order_release);
		}
		catch (const std::bad_alloc&)
		{
			return; // the path stays unknown: its value shows as a number
		}
	}

	// [main and audio] The path of a hash, copied out. The list only grows and its nodes are never rewritten, so a
	// plain walk is enough; no allocation on either thread.
	bool Lv2Plugin::pathText(const Property& property, uint32_t hash, char* out, uint32_t& size) noexcept
	{
		for (const Property::PathNode* node = property.pathHead.load(std::memory_order_acquire); node != nullptr;
			node = node->next)
			if (node->hash == hash)
			{
				const size_t length = std::min(node->path.size(), static_cast<size_t>(Property::g_maxPath - 1));
				std::memcpy(out, node->path.data(), length);
				out[length] = '\0';
				size = static_cast<uint32_t>(length);
				return true;
			}
		return false;
	}

	// [main and audio] Whether the list already has a path for the hash.
	bool Lv2Plugin::pathKnown(const Property& property, uint32_t hash) noexcept
	{
		for (const Property::PathNode* node = property.pathHead.load(std::memory_order_acquire); node != nullptr;
			node = node->next)
			if (node->hash == hash)
				return true;
		return false;
	}

	// [main] Moves what the plugin sent as paths on the audio thread into the properties' lists, and gives each
	// slot back, so that the next paths find a free one.
	void Lv2Plugin::drainIncomingPaths() const
	{
		auto& self = *const_cast<Lv2Plugin*>(this);
		for (Property& property : self.m_properties)
			for (Property::IncomingPath& slot : property.incoming)
			{
				const uint32_t seq = slot.seq.load(std::memory_order_acquire);
				if (seq != 2U)
					continue; // unwritten, or the audio thread is writing it now
				if (slot.size != 0 && slot.size < Property::g_maxPath)
					rememberPath(property, slot.hash, std::string_view(slot.text.data(), slot.size));
				slot.seq.store(0U, std::memory_order_release); // the slot is free again
			}
	}

	Lv2Plugin::Port* Lv2Plugin::changedPort(const plugin::Event& event) noexcept
	{
		if (event.space != plugin::g_coreEventSpace || event.type != plugin::EventType::ParamValue)
			return nullptr;
		const auto found =
			std::lower_bound(m_paramPorts.begin(), m_paramPorts.end(), std::pair(event.param, uint32_t{0}));
		if (found == m_paramPorts.end() || found->first != event.param || !m_ports[found->second].input)
			return nullptr;
		return &m_ports[found->second];
	}

	Lv2Plugin::Property* Lv2Plugin::changedProperty(const plugin::Event& event) noexcept
	{
		if (event.space != plugin::g_coreEventSpace || event.type != plugin::EventType::ParamValue)
			return nullptr;
		Property* const property = propertyOf(event.param);
		return property != nullptr && property->writable ? property : nullptr;
	}

	void Lv2Plugin::applyParam(const plugin::Event& event) noexcept
	{
		if (Port* const port = changedPort(event); port != nullptr)
			setPort(*port, event.value);
		else if (Property* const property = changedProperty(event); property != nullptr)
			setProperty(*property, event.value);
	}

	void Lv2Plugin::keepEvents(const plugin::EventList& events) noexcept
	{
		bool notes = false;
		for (const plugin::Event& event : events)
		{
			if (Port* const port = changedPort(event); port != nullptr)
			{
				port->missed = event.value;
				m_missed = true;
			}
			else if (Property* const property = changedProperty(event); property != nullptr)
			{
				property->missed = event.value;
				m_missed = true;
			}
			else if (event.space == plugin::g_coreEventSpace)
			{
				notes = notes || event.type <= plugin::EventType::NoteExpression ||
					event.type == plugin::EventType::Midi || event.type == plugin::EventType::Midi2;
			}
		}
		if (notes)
			reset();
	}

	void Lv2Plugin::applyMissed() noexcept
	{
		if (!std::exchange(m_missed, false))
			return;
		for (const uint32_t index : m_params)
			if (const std::optional<double> missed = std::exchange(m_ports[index].missed, std::nullopt);
				missed.has_value())
				setPort(m_ports[index], *missed);
		for (Property& property : m_properties)
			if (const std::optional<double> missed = std::exchange(property.missed, std::nullopt); missed.has_value())
			{
				setProperty(property, *missed);
				property.pending = true; // no event carried its frame: the next block sends it at frame 0
			}
	}

	void Lv2Plugin::flushParams(const plugin::EventList& in, plugin::EventList& out) noexcept
	{
		if (!m_gate.tryEnter())
		{
			keepEvents(in);
			return;
		}
		applyMissed();
		for (const plugin::Event& event : in)
		{
			applyParam(event);
			// A flush runs no block: the property's patch:Set goes with the next one that does.
			if (Property* const property = changedProperty(event); property != nullptr)
				property->pending = true;
		}
		takeEdits(out);
		m_gate.leave();
	}

	std::optional<float> Lv2Plugin::controlValue(uint32_t port) const
	{
		if (port >= m_ports.size() || m_ports[port].kind != Kind::Control)
			return std::nullopt;
		return m_ports[port].shown.load(std::memory_order_relaxed);
	}

	void Lv2Plugin::editorWrote(uint32_t port, uint32_t size, uint32_t protocol, const void* data) noexcept
	{
		if (port >= m_ports.size() || !m_ports[port].input || data == nullptr)
			return;
		if (protocol == 0 && size == sizeof(float) && m_ports[port].parameter)
		{
			EditorValue edit;
			std::memcpy(&edit.value, data, sizeof(float));
			editorChanged(port, edit);
		}
		else if (protocol == m_types.eventTransfer && size >= sizeof(LV2_Atom) && m_ports[port].kind == Kind::Atom &&
			lv2_atom_total_size(static_cast<const LV2_Atom*>(data)) <= size)
		{
			m_editorAtoms.write(static_cast<uint16_t>(port + 1), data, size);
		}
	}

	void Lv2Plugin::editorTouched(uint32_t port, bool grabbed) noexcept
	{
		if (port < m_ports.size() && m_ports[port].input && m_ports[port].parameter)
			editorChanged(port, {grabbed ? EditorValue::What::Grabbed : EditorValue::What::Released, 0.0f});
	}

	void Lv2Plugin::editorChanged(uint32_t port, const EditorValue& edit) noexcept
	{
		m_editorValues.write(static_cast<uint16_t>(port + 1), &edit, sizeof(edit));
		if (m_hostParams != nullptr)
			m_hostParams->requestParamFlush();
	}

	void Lv2Plugin::takeEdits(plugin::EventList& out) noexcept
	{
		ipc::MessageHeader header;
		while (const std::byte* message = m_editorValues.read(header))
		{
			EditorValue edit;
			std::memcpy(&edit, message, sizeof(edit));
			Port& port = m_ports[header.type - 1U];
			plugin::Event event;
			event.param = port.info.id;
			switch (edit.what)
			{
			case EditorValue::What::Changed:
				setPort(port, shownValue(port, edit.value));
				event.type = plugin::EventType::ParamValue;
				event.value = shownValue(port, port.value);
				break;
			case EditorValue::What::Grabbed:
				event.type = plugin::EventType::ParamGestureBegin;
				break;
			case EditorValue::What::Released:
				event.type = plugin::EventType::ParamGestureEnd;
				break;
			}
			out.push(event);
		}
	}

	const LV2_Atom* Lv2Plugin::nextForEditor(uint32_t& port) noexcept
	{
		ipc::MessageHeader header;
		const std::byte* const message = m_pluginAtoms.read(header);
		if (message == nullptr)
			return nullptr;
		port = header.type - 1U;
		return reinterpret_cast<const LV2_Atom*>(message);
	}

	// ---- Processing ----

	bool Lv2Plugin::setProcessMode(plugin::ProcessMode mode)
	{
		m_worker.setOffline(mode == plugin::ProcessMode::Offline);
		return true;
	}

	bool Lv2Plugin::activate(double sampleRate, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		if (m_active || !m_instance || !(sampleRate > 0.0) || maxFrames == 0)
			return false;
		if (sampleRate != m_sampleRate || maxFrames > m_maxFrames)
		{
			const Snapshot state = capture(LV2_STATE_IS_POD);
			m_ui.closeEditor();
			if (!instantiate(sampleRate, std::max(maxFrames, m_maxFrames)))
				return false;
			if (state)
				restore(state.get());
		}
		m_transportKnown = false;
		if (m_latencyPort.has_value())
			measureLatency(maxFrames);
		activateInstance();
		// The values are asked for with patch:Get in the first block that runs, also after a state was restored.
		m_askProperties.store(true, std::memory_order_release);
		m_active = true;
		return true;
	}

	// LV2 allows no other call for an instance meanwhile, so not the worker's either.
	void Lv2Plugin::activateInstance()
	{
		const std::scoped_lock lock(m_worker.busy());
		lilv_instance_activate(m_instance.get());
	}

	void Lv2Plugin::deactivateInstance()
	{
		const std::scoped_lock lock(m_worker.busy());
		lilv_instance_deactivate(m_instance.get());
	}

	void Lv2Plugin::measureLatency(uint32_t maxFrames)
	{
		// A plugin only says its latency in run(): a silent block, and then it starts afresh.
		activateInstance();
		connect();
		beginAtoms();
		endAtoms();
		run(maxFrames);
		deactivateInstance();
	}

	void Lv2Plugin::deactivate()
	{
		if (!m_active)
			return;
		m_processing = false;
		deactivateInstance();
		m_active = false;
		applyMissed(); // before another state or instance comes
	}

	bool Lv2Plugin::startProcessing() noexcept
	{
		m_processing.store(m_active, std::memory_order_release);
		return m_active;
	}

	void Lv2Plugin::stopProcessing() noexcept
	{
		m_processing.store(false, std::memory_order_release);
	}

	void Lv2Plugin::reset() noexcept
	{
		// LV2 has no reset that an audio thread may call: the voices end, delay lines keep what they hold.
		m_silenceNotes = true;
		m_transportKnown = false;
		for (const uint32_t index : m_midiInputs)
			if (std::optional<NoteConverter>& converter = m_ports[index].converter; converter.has_value())
				converter->reset();
	}

	plugin::ProcessStatus Lv2Plugin::process(const plugin::Process& process) noexcept
	{
		if (!m_processing.load(std::memory_order_relaxed) || process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		for (uint32_t i = 0; i < process.audioOutputCount; ++i)
			process.audioOutputs[i].constantMask = 0;
		if (!m_gate.tryEnter())
		{
			for (uint32_t i = 0; i < process.audioOutputCount; ++i)
				for (uint32_t c = 0; c < process.audioOutputs[i].channelCount; ++c)
					std::fill_n(process.audioOutputs[i].channels[c], process.frames, 0.0f);
			keepEvents(process.eventsIn);
			return plugin::ProcessStatus::Continue;
		}
		if (m_freeWheelingPort.has_value())
			m_ports[*m_freeWheelingPort].value = process.mode == plugin::ProcessMode::Offline ? 1.0f : 0.0f;
		applyMissed();
		takeEdits(process.eventsOut);

		const plugin::EventList& events = process.eventsIn;
		// A patch: property's change goes to the plugin as a patch:Set at its frame within the block (fillAtoms), and
		// is applied to the mirror before the block runs, so that what the plugin reports during it (a rounded
		// integer, a confirmed file) is the value the mirror keeps.
		for (const plugin::Event& event : events)
			if (event.offset < process.frames && changedProperty(event) != nullptr)
				applyParam(event);
		size_t next = 0;
		for (uint32_t start = 0; start < process.frames;)
		{
			while (next < events.size() && events[next].offset <= start)
			{
				if (changedProperty(events[next]) == nullptr) // applied above
					applyParam(events[next]);
				++next;
			}
			uint32_t end = process.frames;
			for (size_t i = next; i < events.size(); ++i)
				// A control port has one value per run(), so the block splits at its change; a patch: property goes
				// to the plugin as a patch:Set in the atom sequence at its frame, without splitting the block.
				if (events[i].type == plugin::EventType::ParamValue && events[i].space == plugin::g_coreEventSpace &&
					paramProperty(events[i].param) == nullptr)
				{
					end = std::min(end, std::max(events[i].offset, start + plugin::g_minParameterSubBlock));
					break;
				}
			runBlock(process, start, end);
			start = end;
		}
		while (next < events.size())
		{
			if (changedProperty(events[next]) == nullptr || events[next].offset >= process.frames)
				applyParam(events[next]);
			++next;
		}
		reportOutputs(process.frames > 0 ? process.frames - 1 : 0, process.eventsOut);
		m_gate.leave();
		// Without an audio input, or with MIDI to send, silence doesn't say that the plugin is done.
		return m_audioInputs.empty() || !m_midiOutputs.empty() ? plugin::ProcessStatus::Continue
															   : plugin::ProcessStatus::ContinueIfNotQuiet;
	}

	void Lv2Plugin::runBlock(const plugin::Process& process, uint32_t start, uint32_t end) noexcept
	{
		const auto connectPorts = [this, start](const std::vector<AudioPort>& ports, const plugin::AudioBuffer* buffers,
									  uint32_t bufferCount, float* unused)
		{
			for (size_t i = 0; i < ports.size(); ++i)
				for (size_t c = 0; c < ports[i].ports.size(); ++c)
				{
					const bool used = i < bufferCount && c < buffers[i].channelCount;
					lilv_instance_connect_port(
						m_instance.get(), ports[i].ports[c], used ? buffers[i].channels[c] + start : unused);
				}
		};
		connectPorts(m_audioInputs, process.audioInputs, process.audioInputCount, m_silence.data());
		connectPorts(m_audioOutputs, process.audioOutputs, process.audioOutputCount, m_scratch.data());
		beginAtoms();
		fillAtoms(process, start, end);
		endAtoms();
		run(end - start);
		readAtoms(start, end, process.eventsOut);
	}

	void Lv2Plugin::run(uint32_t frames) noexcept
	{
		lilv_instance_run(m_instance.get(), frames);
		m_worker.deliver();
		if (!m_latencyPort.has_value())
			return;
		const float reported = m_ports[*m_latencyPort].value;
		const uint32_t latency = reported > 0.0f && reported < 1e9f ? static_cast<uint32_t>(std::lround(reported)) : 0;
		if (m_latency.exchange(latency, std::memory_order_relaxed) != latency && m_active)
		{
			m_latencyChanged.store(true, std::memory_order_release);
			m_host.requestCallback();
		}
	}

	void Lv2Plugin::onMainThread()
	{
		drainIncomingPaths(); // paths the plugin sent on the audio thread
		if (!m_latencyChanged.exchange(false, std::memory_order_acq_rel) || !m_active)
			return;
		if (m_hostLatency != nullptr)
			m_hostLatency->latencyChanged();
		m_host.requestRestart();
	}

	void Lv2Plugin::beginAtoms() noexcept
	{
		for (Port& port : m_ports)
		{
			if (port.kind != Kind::Atom)
				continue;
			const size_t bytes = port.buffer.size() * sizeof(uint64_t);
			if (port.input)
			{
				lv2_atom_forge_set_buffer(&port.forge, reinterpret_cast<uint8_t*>(port.buffer.data()), bytes);
				lv2_atom_forge_sequence_head(&port.forge, &port.frame, 0);
			}
			else
			{
				// An output says how much room it has.
				auto* const atom = reinterpret_cast<LV2_Atom*>(port.buffer.data());
				atom->type = m_types.chunk;
				atom->size = static_cast<uint32_t>(bytes - sizeof(LV2_Atom));
			}
		}
	}

	void Lv2Plugin::endAtoms() noexcept
	{
		for (Port& port : m_ports)
			if (port.kind == Kind::Atom && port.input)
				lv2_atom_forge_pop(&port.forge, &port.frame);
	}

	void Lv2Plugin::addMidi(Port& port, uint32_t frame, const uint8_t* bytes, uint32_t size) const noexcept
	{
		if (size == 0 || !fits(port.forge, size))
			return;
		lv2_atom_forge_frame_time(&port.forge, frame);
		lv2_atom_forge_atom(&port.forge, size, m_types.midiEvent);
		lv2_atom_forge_write(&port.forge, bytes, size);
	}

	// [audio] A patch:Set for one property at its frame, in the patch input port's sequence: the plugin's own URI as
	// the subject, the property and its value. A file's value is the hash of its path, which names the path to send.
	void Lv2Plugin::addPatchSet(uint32_t frame, const Property& property, double value) noexcept
	{
		if (!m_patchIn.has_value())
			return;
		Port& port = m_ports[*m_patchIn];
		LV2_Atom_Forge& forge = port.forge;
		uint32_t valueBytes = sizeof(LV2_Atom_Float);
		uint32_t pathSize = 0;
		if (property.range == Property::Range::Path)
		{
			if (!pathText(property, static_cast<uint32_t>(value), m_pathScratch.data(), pathSize))
				return; // no file for that value
			valueBytes = static_cast<uint32_t>(sizeof(LV2_Atom)) + lv2_atom_pad_size(pathSize + 1); // a path's NUL too
		}
		else if (property.range == Property::Range::Double || property.range == Property::Range::Long)
		{
			valueBytes = sizeof(LV2_Atom_Double);
		}
		// The object's frame, three keys and three atoms: about 128 bytes, plus the value.
		if (!fits(forge, 128 + valueBytes))
			return;
		LV2_Atom_Forge_Frame object;
		lv2_atom_forge_frame_time(&forge, frame);
		if (lv2_atom_forge_object(&forge, &object, 0, m_types.patchSet) == 0)
		{
			return;
		}
		lv2_atom_forge_key(&forge, m_types.patchSubject);
		lv2_atom_forge_urid(&forge, m_pluginUrid);
		lv2_atom_forge_key(&forge, m_types.patchProperty);
		lv2_atom_forge_urid(&forge, property.urid);
		lv2_atom_forge_key(&forge, m_types.patchValue);
		switch (property.range)
		{
		case Property::Range::Float:
			lv2_atom_forge_float(&forge, static_cast<float>(value));
			break;
		case Property::Range::Double:
			lv2_atom_forge_double(&forge, value);
			break;
		case Property::Range::Int:
			lv2_atom_forge_int(&forge, static_cast<int32_t>(std::lround(value)));
			break;
		case Property::Range::Long:
			lv2_atom_forge_long(&forge, static_cast<int64_t>(std::llround(value)));
			break;
		case Property::Range::Bool:
			lv2_atom_forge_bool(&forge, value >= 0.5);
			break;
		case Property::Range::Path:
			// A path is a null-terminated string: the atom's size counts its NUL.
			lv2_atom_forge_path(&forge, m_pathScratch.data(), pathSize);
			break;
		}
		lv2_atom_forge_pop(&forge, &object);
	}

	// [audio] A patch:Get for one property, answered by the plugin with a patch:Set on its patch output port.
	void Lv2Plugin::addPatchGet(uint32_t frame, const Property& property) noexcept
	{
		if (!m_patchIn.has_value())
			return;
		Port& port = m_ports[*m_patchIn];
		LV2_Atom_Forge& forge = port.forge;
		if (!fits(forge, 96))
			return;
		LV2_Atom_Forge_Frame object;
		lv2_atom_forge_frame_time(&forge, frame);
		if (lv2_atom_forge_object(&forge, &object, 0, m_types.patchGet) == 0)
		{
			return;
		}
		lv2_atom_forge_key(&forge, m_types.patchSubject);
		lv2_atom_forge_urid(&forge, m_pluginUrid);
		lv2_atom_forge_key(&forge, m_types.patchProperty);
		lv2_atom_forge_urid(&forge, property.urid);
		lv2_atom_forge_pop(&forge, &object);
	}

	void Lv2Plugin::addTransport(Port& port, uint32_t frame, const plugin::Transport& transport) const noexcept
	{
		if (!fits(port.forge, g_positionBytes))
			return;
		LV2_Atom_Forge* const forge = &port.forge;
		LV2_Atom_Forge_Frame object;
		lv2_atom_forge_frame_time(forge, frame);
		lv2_atom_forge_object(forge, &object, 0, m_types.position);
		lv2_atom_forge_key(forge, m_types.frame);
		lv2_atom_forge_long(forge, transport.position);
		lv2_atom_forge_key(forge, m_types.speed);
		lv2_atom_forge_float(forge, (transport.flags & plugin::Transport::Playing) != 0 ? 1.0f : 0.0f);
		// LV2 counts in beats of the time signature, GNUbase in quarter notes.
		const double beats = transport.timeSignatureDenominator / 4.0;
		if ((transport.flags & plugin::Transport::MusicalValid) != 0)
		{
			lv2_atom_forge_key(forge, m_types.bar);
			lv2_atom_forge_long(forge, transport.bar);
			lv2_atom_forge_key(forge, m_types.barBeat);
			lv2_atom_forge_float(forge, static_cast<float>((transport.positionQuarters - transport.barStart) * beats));
			lv2_atom_forge_key(forge, m_types.beat);
			lv2_atom_forge_double(forge, transport.positionQuarters * beats);
			lv2_atom_forge_key(forge, m_types.beatUnit);
			lv2_atom_forge_int(forge, transport.timeSignatureDenominator);
			lv2_atom_forge_key(forge, m_types.beatsPerBar);
			lv2_atom_forge_float(forge, transport.timeSignatureNumerator);
		}
		if ((transport.flags & plugin::Transport::TempoValid) != 0)
		{
			lv2_atom_forge_key(forge, m_types.beatsPerMinute);
			lv2_atom_forge_float(forge, static_cast<float>(transport.tempo * beats));
		}
		lv2_atom_forge_pop(forge, &object);
	}

	void Lv2Plugin::fillAtoms(const plugin::Process& process, uint32_t start, uint32_t end) noexcept
	{
		// The values asked for with patch:Get, and the property changes that came while no block ran, go first, at
		// the block's frame 0: an atom sequence is in the order of its frames, and a plugin that writes from the last
		// event to this one reads a frame 0 after a later one as a wrapped-around distance. The waiting patch:Sets
		// come before the patch:Gets, so that the plugin answers the Gets with the values those set.
		if (start == 0 && m_patchIn.has_value())
		{
			for (Property& property : m_properties)
				if (std::exchange(property.pending, false) && property.writable)
					addPatchSet(0, property, property.value);
			if (m_askProperties.exchange(false, std::memory_order_acq_rel))
				for (const Property& property : m_properties)
					addPatchGet(0, property);
		}

		// What the editor sent since the last block.
		ipc::MessageHeader header;
		while (const std::byte* message = m_editorAtoms.read(header))
		{
			LV2_Atom_Forge& forge = m_ports[header.type - 1U].forge;
			if (!fits(forge, header.size))
				continue;
			lv2_atom_forge_frame_time(&forge, 0);
			lv2_atom_forge_write(&forge, message, header.size);
		}
		if (std::exchange(m_silenceNotes, false))
		{
			for (const uint32_t index : m_midiInputs)
				for (uint32_t channel = 0; channel < 16; ++channel)
					for (const uint8_t controller : {uint8_t{120}, uint8_t{123}}) // all sound off, all notes off
					{
						const std::array<uint8_t, 3> message{static_cast<uint8_t>(0xB0U | channel), controller, 0};
						addMidi(m_ports[index], 0, message.data(), 3);
					}
		}

		// The transport, where it isn't what the plugin expects anyway.
		uint32_t heardAt = start;
		uint32_t segment = 0;
		const auto addTransportUntil = [&](uint32_t offset)
		{
			for (; segment < process.transportCount && process.transport[segment].offset <= offset; ++segment)
			{
				const plugin::TransportSegment& now = process.transport[segment];
				if (now.offset < start)
					continue;
				advance(m_transport, now.offset - heardAt, m_sampleRate);
				heardAt = now.offset;
				if (!m_transportKnown || !sameTransport(m_transport, now.transport))
				{
					for (Port& port : m_ports)
						if (port.input && port.time)
							addTransport(port, now.offset - start, now.transport);
				}
				m_transport = now.transport;
				m_transportKnown = true;
			}
		};
		for (const plugin::Event& event : process.eventsIn)
		{
			if (event.offset >= end)
				break;
			if (event.offset < start || event.space != plugin::g_coreEventSpace)
				continue;
			addTransportUntil(event.offset);
			// A patch: property's change goes to the plugin as a patch:Set at its frame, without splitting the block,
			// after the transport's changes that come earlier in the sequence.
			if (const Property* const property = changedProperty(event); property != nullptr)
				addPatchSet(event.offset - start, *property, event.value);
			const size_t notePort = event.port < 0 ? 0 : static_cast<size_t>(event.port);
			if (notePort < m_midiInputs.size())
				addNote(m_ports[m_midiInputs[notePort]], event.offset - start, event, process.eventsIn);
		}
		addTransportUntil(end - 1);
		advance(m_transport, end - heardAt, m_sampleRate);
	}

	void Lv2Plugin::addNote(
		Port& port, uint32_t frame, const plugin::Event& event, const plugin::EventList& list) noexcept
	{
		if (event.type == plugin::EventType::Sysex)
		{
			addMidi(port, frame, list.bytes(event), event.data[1]);
			return;
		}
		if (!port.converter.has_value())
			return;
		m_converted.clear();
		port.converter->convert(event, m_converted);
		for (const plugin::Event& converted : m_converted)
		{
			const uint32_t word = converted.data[0];
			const std::array<uint8_t, 3> bytes{
				static_cast<uint8_t>(word), static_cast<uint8_t>(word >> 8U), static_cast<uint8_t>(word >> 16U)};
			const uint32_t status = bytes[0] & 0xF0U;
			// Program changes and channel pressure have one data byte.
			addMidi(port, frame, bytes.data(), status == 0xC0U || status == 0xD0U ? 2 : 3);
		}
	}

	void Lv2Plugin::readAtoms(uint32_t start, uint32_t end, plugin::EventList& out) noexcept
	{
		// The outputs' events in the order of their frames, as an event list takes them.
		struct Cursor
		{
			const Port* port = nullptr;
			uint32_t index = 0;
			const LV2_Atom_Sequence* sequence = nullptr;
			const LV2_Atom_Event* event = nullptr;
		};
		std::array<Cursor, g_maxAtomOutputs> cursors{};
		size_t count = 0;
		for (uint32_t i = 0; i < m_ports.size() && count < cursors.size(); ++i)
		{
			const Port& port = m_ports[i];
			if (port.kind != Kind::Atom || port.input)
				continue;
			const auto* const sequence = reinterpret_cast<const LV2_Atom_Sequence*>(port.buffer.data());
			// A plugin that wrote nothing left the chunk.
			if (sequence->atom.type == m_types.sequence && sequence->atom.size >= sizeof(LV2_Atom_Sequence_Body))
				cursors[count++] = {&port, i, sequence, lv2_atom_sequence_begin(&sequence->body)};
		}
		const bool editor = m_editorOpen.load(std::memory_order_relaxed);
		for (;;)
		{
			Cursor* first = nullptr;
			for (size_t i = 0; i < count; ++i)
			{
				Cursor& cursor = cursors[i];
				if (!lv2_atom_sequence_is_end(&cursor.sequence->body, cursor.sequence->atom.size, cursor.event) &&
					(first == nullptr || cursor.event->time.frames < first->event->time.frames))
					first = &cursor;
			}
			if (first == nullptr)
				return;
			const LV2_Atom_Event& event = *first->event;
			first->event = lv2_atom_sequence_next(first->event);
			if (editor)
				m_pluginAtoms.write(
					static_cast<uint16_t>(first->index + 1), &event.body, lv2_atom_total_size(&event.body));
			if (event.body.type == m_types.midiEvent && event.body.size > 0 && first->port->midi)
			{
				const auto* const bytes = reinterpret_cast<const uint8_t*>(&event) + sizeof(LV2_Atom_Event);
				const auto offset =
					static_cast<uint32_t>(std::clamp<int64_t>(start + event.time.frames, start, end - 1));
				takeMidi(first->port->notePort, offset, bytes, event.body.size, out);
			}
			else if (event.body.type == m_types.object && first->port->patch)
			{
				const auto* const object = reinterpret_cast<const LV2_Atom_Object*>(&event.body);
				if (object->body.otype == m_types.patchSet)
					takePatch(start, end, static_cast<uint32_t>(event.time.frames), *object, out);
			}
		}
	}

	// A patch:Set that the plugin sent, on its patch output port: the property's new value as an output event. A file
	// comes as a path, whose hash is the parameter's value, and is remembered so that its text can be given back.
	void Lv2Plugin::takePatch(
		uint32_t start, uint32_t end, uint32_t frame, const LV2_Atom_Object& object, plugin::EventList& out) noexcept
	{
		const LV2_Atom* propertyAtom = nullptr;
		const LV2_Atom* value = nullptr;
		lv2_atom_object_get(&object, m_types.patchProperty, &propertyAtom, m_types.patchValue, &value, 0);
		if (propertyAtom == nullptr || propertyAtom->type != m_types.urid || value == nullptr)
			return;
		const LV2_URID urid = reinterpret_cast<const LV2_Atom_URID*>(propertyAtom)->body;
		Property* property = nullptr;
		for (Property& each : m_properties)
			if (each.urid == urid)
			{
				property = &each;
				break;
			}
		if (property == nullptr)
			return;
		double number = 0.0;
		if (value->type == m_types.path)
		{
			// A path is a null-terminated string: the atom's size counts its NUL, which isn't part of the path.
			uint32_t length = value->size;
			const char* const text = reinterpret_cast<const char*>(value + 1);
			while (length > 0 && text[length - 1] == '\0')
				--length;
			if (length == 0 || length >= Property::g_maxPath)
				return;
			const std::string_view path(text, length);
			number = static_cast<double>(hashOf(path));
			// The audio thread can't grow the list (it would allocate), so it leaves a path the list doesn't have
			// yet for the main thread, in an intake slot.
			if (!pathKnown(*property, static_cast<uint32_t>(number)))
				for (Property::IncomingPath& slot : property->incoming)
				{
					uint32_t expected = 0;
					if (slot.seq.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel))
					{
						slot.hash = static_cast<uint32_t>(number);
						slot.size = length;
						std::memcpy(slot.text.data(), text, length);
						slot.seq.store(2U, std::memory_order_release);
						m_host.requestCallback(); // the main thread moves it into the list
						break;
					}
				}
		}
		else if (value->type == m_types.floatType && value->size == sizeof(float))
		{
			float number32 = 0.0f;
			std::memcpy(&number32, value + 1, sizeof(number32));
			number = number32;
		}
		else if (value->type == m_types.doubleType && value->size == sizeof(double))
		{
			std::memcpy(&number, value + 1, sizeof(number));
		}
		else if ((value->type == m_types.intType || value->type == m_types.boolType) && value->size == sizeof(int32_t))
		{
			int32_t number32 = 0;
			std::memcpy(&number32, value + 1, sizeof(number32));
			number = number32;
		}
		else if (value->type == m_types.longType && value->size == sizeof(int64_t))
		{
			int64_t number64 = 0;
			std::memcpy(&number64, value + 1, sizeof(number64));
			number = static_cast<double>(number64);
		}
		else
		{
			return;
		}
		if (!std::isfinite(number))
			return;
		const uint64_t bits = bitsOf(number);
		if (property->shown.exchange(bits, std::memory_order_acq_rel) == bits)
			return; // what we sent, or already reported
		property->value = number;
		plugin::Event event;
		event.offset = static_cast<uint32_t>(std::clamp<int64_t>(start + frame, start, end - 1));
		event.type = plugin::EventType::ParamValue;
		event.flags = plugin::Event::DontRecord;
		event.param = property->info.id;
		event.value = number;
		out.push(event);
	}

	void Lv2Plugin::takeMidi(
		int16_t port, uint32_t offset, const uint8_t* bytes, uint32_t size, plugin::EventList& out) noexcept
	{
		if (bytes[0] == 0xF0 || size > 3)
		{
			out.pushSysex(offset, port, bytes, size);
			return;
		}
		plugin::Event midi;
		midi.offset = offset;
		midi.type = plugin::EventType::Midi;
		midi.port = port;
		for (uint32_t i = 0; i < size; ++i)
			midi.data[0] |= static_cast<uint32_t>(bytes[i]) << (8U * i);
		out.push(midi);
	}

	void Lv2Plugin::reportOutputs(uint32_t offset, plugin::EventList& out) noexcept
	{
		for (const uint32_t index : m_params)
		{
			Port& port = m_ports[index];
			if (port.input || port.value == port.shown.load(std::memory_order_relaxed) || !std::isfinite(port.value))
				continue;
			port.shown.store(port.value, std::memory_order_relaxed);
			plugin::Event event;
			event.offset = offset;
			event.type = plugin::EventType::ParamValue;
			event.flags = plugin::Event::DontRecord;
			event.param = port.info.id;
			event.value = port.value;
			out.push(event);
		}
	}

	// ---- State and presets ----

	Lv2Plugin::Snapshot Lv2Plugin::capture(uint32_t flags)
	{
		drainIncomingPaths();
		deliverPending(); // a change that waits for a block belongs to the state too
		const auto portValue = [](const char* symbol, void* self, uint32_t* size, uint32_t* type) -> const void*
		{
			// The snapshot copies each value before it asks for the next one.
			thread_local float value = 0.0f;
			const auto& plugin = *static_cast<Lv2Plugin*>(self);
			value = plugin.controlValue(plugin.portIndex(symbol)).value_or(0.0f);
			*size = sizeof(value);
			*type = plugin.m_types.floatType;
			return &value;
		};
		if (!m_instance)
			return {nullptr, lilv_state_free};
		return {lilv_state_new_from_instance(m_plugin, m_instance.get(), Urids::instance().mapFeature(), nullptr,
					nullptr, nullptr, nullptr, portValue, this, flags, m_features.data()),
			lilv_state_free};
	}

	void Lv2Plugin::restoreValue(std::string_view symbol, const void* value, uint32_t size, uint32_t type) noexcept
	{
		const uint32_t index = portIndex(symbol);
		if (index >= m_ports.size() || !m_ports[index].input || !m_ports[index].parameter)
			return;
		const auto read = [value, size](auto number) -> std::optional<float>
		{
			if (size != sizeof(number))
				return std::nullopt;
			std::memcpy(&number, value, sizeof(number));
			return static_cast<float>(number);
		};
		std::optional<float> number;
		if (type == m_types.floatType)
			number = read(float{});
		else if (type == m_types.doubleType)
			number = read(double{});
		else if (type == m_types.intType || type == m_types.boolType)
			number = read(int32_t{});
		else if (type == m_types.longType)
			number = read(int64_t{});
		if (number.has_value())
			setPort(m_ports[index], shownValue(m_ports[index], *number));
	}

	void Lv2Plugin::restore(const LilvState* state)
	{
		const auto setValue = [](const char* symbol, void* self, const void* value, uint32_t size, uint32_t type)
		{ static_cast<Lv2Plugin*>(self)->restoreValue(symbol, value, size, type); };
		// The work that the plugin asks for while it restores runs at once, and neither its worker nor run() meanwhile.
		const LV2_Feature work{LV2_WORKER__schedule, m_worker.restoreFeature()};
		std::vector<const LV2_Feature*> features = m_features;
		features.front() = &work;
		const std::scoped_lock lock(m_worker.busy());
		m_gate.enter();
		lilv_state_restore(state, m_instance.get(), setValue, this, 0, features.data());
		// The state is only complete with the work's answers, and it may be saved before the next run().
		m_worker.deliver();
		for (Property& property : m_properties)
			property.pending = false; // the state's values win over what waited; they come back with patch:Get
		m_gate.leave();
		m_askProperties.store(true, std::memory_order_release); // read what the state set, in the next block
	}

	// [main] Gives the property changes that wait for a block to the plugin with a run() of 0 frames, so that a state
	// saved before any block runs holds them too. An inactive instance is activated for the one run, as
	// measureLatency() does.
	void Lv2Plugin::deliverPending()
	{
		if (!m_instance || !m_patchIn.has_value())
			return;
		m_gate.enter();
		bool any = false;
		for (const Property& property : m_properties)
			if (property.pending && property.writable)
			{
				any = true;
				break;
			}
		if (any)
		{
			const bool wasActive = m_active;
			if (!wasActive)
			{
				activateInstance();
				connect();
			}
			// A plugin that passes a patch:Set on with schedule_work, as a sampler its file, only gets it in its
			// state through the work's answer, so the work runs at once for this one run() and run() delivers it.
			const bool wasOffline = m_worker.offline();
			m_worker.setOffline(true);
			beginAtoms();
			for (Property& property : m_properties)
				if (std::exchange(property.pending, false) && property.writable)
					addPatchSet(0, property, property.value);
			endAtoms();
			run(0);
			m_worker.setOffline(wasOffline);
			if (!wasActive)
				deactivateInstance();
		}
		m_gate.leave();
	}

	bool Lv2Plugin::saveState(std::vector<uint8_t>& data, plugin::StateContext context)
	{
		// A preset is for other computers too.
		const uint32_t flags =
			LV2_STATE_IS_POD | (context == plugin::StateContext::Preset ? uint32_t{LV2_STATE_IS_PORTABLE} : 0U);
		const Snapshot state = capture(flags);
		if (!state)
			return false;
		char* const text = lilv_state_to_string(m_bundle->world(), Urids::instance().mapFeature(),
			Urids::instance().unmapFeature(), state.get(), "urn:gnubase:state", nullptr);
		if (text == nullptr)
			return false;
		data.assign(text, text + std::strlen(text));
		lilv_free(text);
		return true;
	}

	bool Lv2Plugin::loadState(const uint8_t* data, size_t size, plugin::StateContext /*context*/)
	{
		if (data == nullptr || size == 0)
			return false;
		const std::string text(reinterpret_cast<const char*>(data), size);
		const Snapshot state(
			lilv_state_new_from_string(m_bundle->world(), Urids::instance().mapFeature(), text.c_str()),
			lilv_state_free);
		// Another plugin's state is none of this one's.
		if (!state || textOf(lilv_state_get_plugin_uri(state.get())) != m_descriptor.formatId)
			return false;
		restore(state.get());
		return true;
	}

	std::vector<plugin::PresetInfo> Lv2Plugin::presets()
	{
		LilvWorld* const world = m_bundle->installed();
		// A node belongs to its world, so none of the bundle's own fit here.
		const auto uri = [world](const std::string& text) { return Node(lilv_new_uri(world, text.c_str())); };
		const Node type = uri("http://www.w3.org/1999/02/22-rdf-syntax-ns#type");
		const Node presetType = uri(LV2_PRESETS__Preset);
		const Node label = uri("http://www.w3.org/2000/01/rdf-schema#label");
		const Node bank = uri(LV2_PRESETS__bank);
		std::vector<plugin::PresetInfo> presets;
		LilvNodes* const found =
			lilv_world_find_nodes(world, nullptr, uri(LV2_CORE__appliesTo).get(), uri(m_descriptor.formatId).get());
		LILV_FOREACH(nodes, i, found)
		{
			const LilvNode* const node = lilv_nodes_get(found, i);
			if (!lilv_node_is_uri(node) || !lilv_world_ask(world, node, type.get(), presetType.get()))
				continue;
			lilv_world_load_resource(world, node);
			plugin::PresetInfo preset;
			preset.key = textOf(node);
			preset.name = takeText(lilv_world_get(world, node, label.get(), nullptr));
			if (preset.name.empty())
				preset.name = preset.key;
			if (const Node in(lilv_world_get(world, node, bank.get(), nullptr)); in)
				preset.category = takeText(lilv_world_get(world, in.get(), label.get(), nullptr));
			preset.flags = plugin::PresetInfo::Factory;
			presets.push_back(std::move(preset));
		}
		lilv_nodes_free(found);
		std::sort(presets.begin(), presets.end(),
			[](const auto& a, const auto& b) { return std::tie(a.name, a.key) < std::tie(b.name, b.key); });
		return presets;
	}

	bool Lv2Plugin::loadPreset(const plugin::PresetInfo& preset)
	{
		LilvWorld* const world = m_bundle->installed();
		const Node node(lilv_new_uri(world, preset.key.c_str()));
		const Node appliesTo(lilv_new_uri(world, LV2_CORE__appliesTo));
		const Node own(lilv_new_uri(world, m_descriptor.formatId.c_str()));
		// Not by the plugin that the state names: a preset may be for several.
		if (!node || !lilv_world_ask(world, node.get(), appliesTo.get(), own.get()))
			return false;
		lilv_world_load_resource(world, node.get());
		const Snapshot state(
			lilv_state_new_from_world(world, Urids::instance().mapFeature(), node.get()), lilv_state_free);
		if (!state)
			return false;
		restore(state.get());
		if (m_hostParams != nullptr)
			m_hostParams->rescanParams(plugin::HostParams::Values);
		return true;
	}
}
