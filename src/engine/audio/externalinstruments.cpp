// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/externalinstruments.h"
#include "engine/audio/audioengine.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/plugins/pluginslot.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::string_view g_prefix = "externalInstrument:";
		constexpr const char* g_setting = "audio.externalInstruments";
		constexpr const char* g_favorites = "audio.externalInstrumentFavorites";

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Copies the return channels into the track's channels with a gain, gliding from one gain to the other: one to
		// one if there are as many, a mono return to every channel, the average into a mono destination, and otherwise
		// the channels both have. Null channels are silent.
		void convert(const float* const* from, size_t fromCount, float* const* to, size_t toCount, uint32_t frames,
			float gainFrom, float gainTo) noexcept
		{
			const float step = (gainTo - gainFrom) / static_cast<float>(frames);
			const auto add = [&](const float* source, float* target, float share)
			{
				if (source == nullptr)
					return;
				for (uint32_t i = 0; i < frames; ++i)
				{
					// The end gain itself once it stands, so that a unity gain passes the samples unchanged.
					const float gain = gainFrom == gainTo ? gainTo : gainFrom + (step * static_cast<float>(i + 1));
					target[i] += source[i] * gain * share;
				}
			};
			for (size_t t = 0; t < toCount; ++t)
			{
				std::fill_n(to[t], frames, 0.0f);
				if (toCount == 1 && fromCount > 1)
					for (size_t f = 0; f < fromCount; ++f)
						add(from[f], to[t], 1.0f / static_cast<float>(fromCount));
				else if (fromCount == 1 || t < fromCount)
					add(from[fromCount == 1 ? 0 : t], to[t], 1.0f);
			}
		}

		Json portsSchema()
		{
			return {
				{"type", "array"}, {"minItems", 1}, {"maxItems", g_maxAudioChannels}, {"items", {{"type", "string"}}}};
		}

		Json instrumentProperties()
		{
			const Json gain = {{"type", "number"}, {"minimum", -144}, {"maximum", 24}};
			return {{"returnPorts", portsSchema()},
				{"delay", {{"type", "number"}, {"minimum", -1000}, {"maximum", 1000}}}, {"returnGain", gain},
				{"midiDevice", {{"type", "string"}}}};
		}

		Json withMidiDevice(const Json& instrument)
		{
			if (!instrument.is_object() || instrument.contains("midiDevice"))
				return instrument;
			Json result = instrument;
			result["midiDevice"] = "";
			return result;
		}

		Json parametersSchema(bool settings)
		{
			Json properties = settings ? instrumentProperties() : Json::object();
			properties["name"] = {{"type", "string"}, {"minLength", 1}};
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", {"name"}},
				{"additionalProperties", false}};
		}

		// A stereo return on no ports yet.
		Json newInstrument()
		{
			const Json none = {"", ""};
			return {{"returnPorts", none}, {"delay", 0.0}, {"returnGain", 0.0}, {"midiDevice", ""}};
		}

		Json named(const std::string& name, Json instrument)
		{
			instrument["name"] = name;
			return instrument;
		}

		// The device channels of an instrument's named ports, -1 for one that is empty or that the device doesn't have.
		std::vector<int> portIndices(const Json& ports, const std::vector<std::string>& device)
		{
			std::vector<int> indices;
			for (const Json& port : ports)
			{
				const auto found = std::find(device.begin(), device.end(), port.get<std::string>());
				indices.push_back(
					found == device.end() || found->empty() ? -1 : static_cast<int>(found - device.begin()));
			}
			return indices;
		}

		float linear(const Json& instrument, const char* gain)
		{
			return static_cast<float>(std::pow(10.0, instrument.at(gain).get<double>() / 20.0));
		}
	}

	std::optional<std::string> externalInstrumentName(std::string_view plugin)
	{
		if (plugin.substr(0, g_prefix.size()) != g_prefix)
			return std::nullopt;
		return std::string(plugin.substr(g_prefix.size()));
	}

	Json externalInstrumentsSchema()
	{
		return {{"type", "object"},
			{"additionalProperties",
				{{"type", "object"}, {"properties", instrumentProperties()},
					{"required", {"returnPorts", "delay", "returnGain"}}, {"additionalProperties", false}}}};
	}

	ExternalInstrument::ExternalInstrument(std::string name, ExternalInstrumentSetup setup, uint32_t channels)
		: m_setup(std::move(setup)), m_channels(channels)
	{
		m_descriptor.id = std::string(g_prefix) + name;
		m_descriptor.format = "externalInstrument";
		m_descriptor.formatId = name;
		m_descriptor.name = std::move(name);
		m_descriptor.features = {"instrument"};
	}

	void ExternalInstrument::setReturnGain(float gain) noexcept
	{
		m_returnGain.store(gain, std::memory_order_relaxed);
	}

	void ExternalInstrument::setInputs(const float* const* inputs, int channels) noexcept
	{
		for (size_t c = 0; c < m_backs.size(); ++c)
		{
			const int port = m_setup.returnPorts[c];
			m_backs[c] = port >= 0 && port < channels ? inputs[port] : nullptr;
		}
	}

	bool ExternalInstrument::activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		m_maxFrames = maxFrames;
		m_backs.assign(m_setup.returnPorts.size(), nullptr);
		return true;
	}

	plugin::ProcessStatus ExternalInstrument::process(const plugin::Process& process) noexcept
	{
		if (process.audioOutputCount != 1 || process.frames == 0 || process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		const float gain = m_returnGain.load(std::memory_order_relaxed);
		const plugin::AudioBuffer& out = process.audioOutputs[0];
		convert(m_backs.data(), m_backs.size(), out.channels, out.channelCount, process.frames,
			m_lastReturnGain < 0.0f ? gain : m_lastReturnGain, gain);
		m_lastReturnGain = gain;
		return plugin::ProcessStatus::Continue;
	}

	void* ExternalInstrument::extension(std::string_view id)
	{
		return plugin::provide<plugin::AudioPorts, plugin::Latency>(this, id);
	}

	bool ExternalInstrument::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		if (input || index != 0)
			return false;
		info.id = 0;
		info.name = "Return";
		info.channelCount = m_channels;
		info.layout = plugin::ChannelLayout::Other;
		if (m_channels == 1)
			info.layout = plugin::ChannelLayout::Mono;
		else if (m_channels == 2)
			info.layout = plugin::ChannelLayout::Stereo;
		info.flags = plugin::AudioPortInfo::Main;
		return true;
	}

	std::shared_ptr<const ExternalInstrumentSetup> AudioEngine::externalInstrumentSetup(const std::string& plugin) const
	{
		// A private render only has hardware to take the return from when it needs it (renderMixdown).
		const std::optional<std::string> name = externalInstrumentName(plugin);
		if (!name || (m_renderJob != nullptr && !m_hardware))
			return nullptr;
		const auto instrument = m_externalInstruments.find(*name);
		if (instrument == m_externalInstruments.end())
			return nullptr;
		auto setup = std::make_shared<ExternalInstrumentSetup>();
		setup->returnPorts =
			portIndices(instrument->at("returnPorts"), m_hardware ? m_hardware->setup().inputPorts : m_inputPorts);
		const int64_t delay =
			std::llround(instrument->at("delay").get<double>() * m_device->format().sampleRate / 1000.0);
		setup->latency = static_cast<uint32_t>(std::max<int64_t>(deviceRoundTrip() + delay, 0));
		return setup;
	}

	std::vector<ExternalInstrument*> AudioEngine::externalInstrumentSlots() const
	{
		std::vector<ExternalInstrument*> slots;
		for (const auto& entry : m_instruments)
		{
			const auto slot = std::dynamic_pointer_cast<plugins::PluginSlot>(entry.second.playing);
			if (!slot)
				continue;
			auto* external = dynamic_cast<ExternalInstrument*>(&slot->plugin());
			if (external == nullptr)
				continue;
			if (const auto setting = m_externalInstruments.find(external->descriptor().name);
				setting != m_externalInstruments.end())
				external->setReturnGain(linear(*setting, "returnGain"));
			slots.push_back(external);
		}
		return slots;
	}

	Json AudioEngine::externalInstruments() const
	{
		std::set<std::string> used;
		for (const RenderChannel& channel : m_snapshots.latest().channels)
			if (channel.instrumentSlot)
				if (std::optional<std::string> name = externalInstrumentName(channel.instrumentSlot->plugin))
					used.insert(std::move(*name));
		const auto missing = [this](const Json& ports)
		{
			Json names = Json::array();
			for (const Json& port : ports)
				if (const auto wanted = port.get<std::string>(); m_device && !wanted.empty() &&
					std::find(m_inputPorts.begin(), m_inputPorts.end(), wanted) == m_inputPorts.end())
					names.push_back(wanted);
			return names;
		};
		Json instruments = Json::array();
		for (const auto& [name, instrument] : m_settings.value(g_setting).items())
		{
			Json listed = named(name, withMidiDevice(instrument));
			listed["used"] = used.erase(name) != 0;
			listed["missingPorts"] = missing(instrument.at("returnPorts"));
			instruments.push_back(std::move(listed));
		}
		Json favorites = Json::array();
		for (const auto& [name, instrument] : m_settings.value(g_favorites).items())
			favorites.push_back(named(name, withMidiDevice(instrument)));
		return {{"instruments", std::move(instruments)}, {"missing", used}, {"favorites", std::move(favorites)}};
	}

	void AudioEngine::registerExternalInstrumentCommands(Engine& engine)
	{
		const Json parameters = parametersSchema(true);
		const Json result = {
			{"type", "object"}, {"properties", {{"instrument", parameters}}}, {"required", {"instrument"}}};
		const std::string settings =
			"returnPorts has one device input port name per return channel (audio.ports: 1 for mono, 2 for stereo, up "
			"to 16), empty for a channel that uses none; several instruments and busses may share a port. delay is the "
			"hardware's own latency in milliseconds (-1000 to 1000), on top of the device's input and output latency, "
			"which is always compensated. returnGain is in dB (-144 to 24). midiDevice is the installed MIDI device "
			"whose output port plays the track's MIDI, empty for none. ";
		const auto change = [&engine](CommandContext& context, bool add)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			Json changed;
			engine.modifySetting(context, g_setting,
				[&](const Json& value)
				{
					require(value.contains(name) != add,
						(add ? "there is already an external instrument " : "there is no external instrument ") + name);
					Json instruments = value;
					changed = add ? newInstrument() : withMidiDevice(value.at(name));
					changed.update(context.parameters());
					changed.erase("name");
					instruments[name] = changed;
					return instruments;
				});
			return Json{{"instrument", named(name, std::move(changed))}};
		};
		engine.registerCommand(
			{"externalInstrument.add", 1,
				"Sets up an external instrument (reference manual pp. 48-50), a hardware instrument whose audio comes "
				"back into the audio device, in the user setting audio.externalInstruments. An instrument track plays "
				"it with channel.set instrument \"externalInstrument:<name>\": its MIDI leaves on the output port of "
				"its associated MIDI device, and the slot's audio is what comes in on the return ports, with delay "
				"compensation. name must be new. Without ports it is stereo and silent. " +
					settings + "Emits settings.changed. Returns the instrument.",
				parameters, result, false},
			[change](CommandContext& context) { return change(context, true); });
		engine.registerCommand(
			{"externalInstrument.set", 1,
				"Changes an external instrument; what is left out stays. Tracks that play it follow at once, also "
				"while "
				"playing: the return gain glides, and other changes make the slot's connection again. " +
					settings + "Emits settings.changed. Returns the instrument.",
				parameters, result, false},
			[change](CommandContext& context) { return change(context, false); });
		const auto remove = [&engine](CommandContext& context, const char* setting, const std::string& missing)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			engine.modifySetting(context, setting,
				[&](const Json& value)
				{
					require(value.contains(name), missing + name);
					Json instruments = value;
					instruments.erase(name);
					return instruments;
				});
			return Json::object();
		};
		engine.registerCommand(
			{"externalInstrument.remove", 1,
				"Removes an external instrument from the user setting audio.externalInstruments. Tracks that play it "
				"stay in their projects: their instrument is unavailable and silent until one of that name is set up "
				"again. Emits settings.changed.",
				parametersSchema(false), {{"type", "object"}}, false},
			[remove](CommandContext& context)
			{ return remove(context, g_setting, "there is no external instrument "); });
		// Copies the named instrument from one of the two settings into the other, over one of the same name there.
		const auto copy = [&engine](
							  CommandContext& context, const char* from, const char* to, const std::string& missing)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			const Json instruments = engine.setting(from);
			require(instruments.contains(name), missing + name);
			const Json copiedInstrument = withMidiDevice(instruments.at(name));
			engine.modifySetting(context, to,
				[&](const Json& value)
				{
					Json copied = value;
					copied[name] = copiedInstrument;
					return copied;
				});
			return Json{{"instrument", named(name, copiedInstrument)}};
		};
		engine.registerCommand(
			{"externalInstrument.saveFavorite", 1,
				"Add Selected Instrument to Favorites (reference manual pp. 50-51): keeps an external instrument's "
				"settings as the favorite of its name, over the one there was, in the user setting "
				"audio.externalInstrumentFavorites. Changing or removing the instrument leaves the favorite as it is. "
				"Emits settings.changed. Returns what was kept.",
				parametersSchema(false), result, false},
			[copy](CommandContext& context)
			{ return copy(context, g_setting, g_favorites, "there is no external instrument "); });
		engine.registerCommand(
			{"externalInstrument.applyFavorite", 1,
				"Recalls a favorite (externalInstrument.saveFavorite, reference manual p. 51): sets the external "
				"instrument of its name up with the favorite's settings, a new one or in place of what it has. Emits "
				"settings.changed. Returns the instrument.",
				parametersSchema(false), result, false},
			[copy](CommandContext& context)
			{ return copy(context, g_favorites, g_setting, "there is no external instrument favorite "); });
		engine.registerCommand(
			{"externalInstrument.removeFavorite", 1,
				"Removes a favorite (externalInstrument.saveFavorite); the external instrument of its name stays. "
				"Emits settings.changed.",
				parametersSchema(false), {{"type", "object"}}, false},
			[remove](CommandContext& context)
			{ return remove(context, g_favorites, "there is no external instrument favorite "); });
		Json listed = parameters;
		listed["properties"]["used"] = {{"type", "boolean"}};
		listed["properties"]["missingPorts"] = {{"type", "array"}, {"items", {{"type", "string"}}}};
		listed["required"].insert(listed["required"].end(), {"used", "missingPorts"});
		engine.registerCommand(
			{"externalInstrument.list", 1,
				"The external instruments that are set up, by name, each with its settings (externalInstrument.add), "
				"used (whether the instrument of a track of the project is it) and missingPorts (the names of its "
				"return ports that the open audio device doesn't have, which stay silent). missing names the external "
				"instruments that tracks of the project play but that aren't set up on this computer: "
				"externalInstrument.add with the name connects them again. favorites are the settings kept with "
				"externalInstrument.saveFavorite, by name.",
				{{"type", "object"}, {"additionalProperties", false}},
				{{"type", "object"},
					{"properties",
						{{"instruments", {{"type", "array"}, {"items", listed}}},
							{"missing", {{"type", "array"}, {"items", {{"type", "string"}}}}},
							{"favorites", {{"type", "array"}, {"items", parameters}}}}},
					{"required", {"instruments", "missing", "favorites"}}},
				true},
			[this](CommandContext&) { return externalInstruments(); });
	}
}
