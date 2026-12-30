// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/externaleffects.h"
#include "engine/audio/audioengine.h"
#include "engine/engine.h"
#include "engine/plugins/pluginslot.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <set>
#include <thread>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::string_view g_prefix = "external:";
		constexpr const char* g_setting = "audio.externalEffects";
		constexpr const char* g_favorites = "audio.externalEffectFavorites";
		constexpr float g_clickLevel = 0.5f;
		constexpr float g_quietest = 0.002f; // -54 dBFS: a click that comes back softer isn't told from noise

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Copies from's channels into to's, gliding from one gain to the other: one to one if there are as many, a
		// mono source to every channel, the average into a mono destination, and otherwise the channels both have.
		// Null channels are silent.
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

		Json effectProperties()
		{
			const Json gain = {{"type", "number"}, {"minimum", -144}, {"maximum", 24}};
			return {{"sendPorts", portsSchema()}, {"returnPorts", portsSchema()},
				{"delay", {{"type", "number"}, {"minimum", -1000}, {"maximum", 1000}}}, {"sendGain", gain},
				{"returnGain", gain}, {"midiDevice", {{"type", "string"}}}};
		}

		Json withMidiDevice(const Json& effect)
		{
			if (!effect.is_object() || effect.contains("midiDevice"))
				return effect;
			Json result = effect;
			result["midiDevice"] = "";
			return result;
		}

		Json parametersSchema(bool settings)
		{
			Json properties = settings ? effectProperties() : Json::object();
			properties["name"] = {{"type", "string"}, {"minLength", 1}};
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", {"name"}},
				{"additionalProperties", false}};
		}

		// A stereo send and return on no ports yet.
		Json newEffect()
		{
			const Json none = {"", ""};
			return {{"sendPorts", none}, {"returnPorts", none}, {"delay", 0.0}, {"sendGain", 0.0}, {"returnGain", 0.0},
				{"midiDevice", ""}};
		}

		Json named(const std::string& name, Json effect)
		{
			effect["name"] = name;
			return effect;
		}

		// The device channels of an effect's named ports, -1 for one that is empty or that the device doesn't have.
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

		float linear(const Json& effect, const char* gain)
		{
			return static_cast<float>(std::pow(10.0, effect.at(gain).get<double>() / 20.0));
		}
	}

	std::optional<std::string> externalEffectName(std::string_view plugin)
	{
		if (plugin.substr(0, g_prefix.size()) != g_prefix)
			return std::nullopt;
		return std::string(plugin.substr(g_prefix.size()));
	}

	Json externalEffectsSchema()
	{
		return {{"type", "object"},
			{"additionalProperties",
				{{"type", "object"}, {"properties", effectProperties()},
					{"required", {"sendPorts", "returnPorts", "delay", "sendGain", "returnGain"}},
					{"additionalProperties", false}}}};
	}

	ExternalEffect::ExternalEffect(std::string name, ExternalEffectSetup setup, uint32_t channels)
		: m_setup(std::move(setup)), m_channels(channels)
	{
		m_descriptor.id = std::string(g_prefix) + name;
		m_descriptor.format = "external";
		m_descriptor.formatId = name;
		m_descriptor.name = std::move(name);
		m_descriptor.features = {"audio-effect"};
	}

	void ExternalEffect::setGains(float send, float back) noexcept
	{
		m_sendGain.store(send, std::memory_order_relaxed);
		m_returnGain.store(back, std::memory_order_relaxed);
	}

	void ExternalEffect::setInputs(const float* const* inputs, int channels) noexcept
	{
		m_sent = 0;
		for (size_t c = 0; c < m_backs.size(); ++c)
		{
			const int port = m_setup.returnPorts[c];
			m_backs[c] = port >= 0 && port < channels ? inputs[port] : nullptr;
		}
	}

	void ExternalEffect::addSends(float* const* outputs, int channels, uint32_t frames) const noexcept
	{
		for (size_t c = 0; c < m_sends.size(); ++c)
			if (const int port = m_setup.sendPorts[c]; port >= 0 && port < channels)
				for (uint32_t i = 0; i < std::min(frames, m_sent); ++i)
					outputs[port][i] += m_sends[c][i];
	}

	bool ExternalEffect::activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t maxFrames)
	{
		m_maxFrames = maxFrames;
		m_sent = 0;
		m_send.assign(m_setup.sendPorts.size() * maxFrames, 0.0f);
		m_sends.clear();
		for (size_t c = 0; c < m_setup.sendPorts.size(); ++c)
			m_sends.push_back(m_send.data() + (c * maxFrames));
		m_backs.assign(m_setup.returnPorts.size(), nullptr);
		return true;
	}

	plugin::ProcessStatus ExternalEffect::process(const plugin::Process& process) noexcept
	{
		if (process.audioInputCount != 1 || process.audioOutputCount != 1 || process.frames == 0 ||
			process.frames > m_maxFrames)
			return plugin::ProcessStatus::Error;
		const float send = m_sendGain.load(std::memory_order_relaxed);
		const float back = m_returnGain.load(std::memory_order_relaxed);
		const plugin::AudioBuffer& in = process.audioInputs[0];
		const plugin::AudioBuffer& out = process.audioOutputs[0];
		convert(in.channels, in.channelCount, m_sends.data(), m_sends.size(), process.frames,
			m_lastSendGain < 0.0f ? send : m_lastSendGain, send);
		convert(m_backs.data(), m_backs.size(), out.channels, out.channelCount, process.frames,
			m_lastReturnGain < 0.0f ? back : m_lastReturnGain, back);
		m_lastSendGain = send;
		m_lastReturnGain = back;
		m_sent = process.frames;
		return plugin::ProcessStatus::Continue;
	}

	void* ExternalEffect::extension(std::string_view id)
	{
		return plugin::provide<plugin::AudioPorts, plugin::Latency>(this, id);
	}

	bool ExternalEffect::audioPortInfo(bool input, uint32_t index, plugin::AudioPortInfo& info) const
	{
		if (index != 0)
			return false;
		info.id = 0;
		info.name = input ? "Send" : "Return";
		info.channelCount = m_channels;
		info.layout = plugin::ChannelLayout::Other;
		if (m_channels == 1)
			info.layout = plugin::ChannelLayout::Mono;
		else if (m_channels == 2)
			info.layout = plugin::ChannelLayout::Stereo;
		info.flags = plugin::AudioPortInfo::Main;
		return true;
	}

	DelayMeasurement::DelayMeasurement(ExternalEffectSetup ports, double sampleRate, uint32_t roundTrip)
		: m_ports(std::move(ports)), m_roundTrip(roundTrip),
		  m_click(static_cast<size_t>(sampleRate / 10.0) + roundTrip),
		  m_heard(m_click + roundTrip + static_cast<size_t>(sampleRate), 0.0f)
	{
	}

	bool DelayMeasurement::process(const audio::DeviceBlock& block, int inputs, int outputs) noexcept
	{
		for (uint32_t i = 0; i < block.frames && m_position < m_heard.size(); ++i, ++m_position)
		{
			for (const int port : m_ports.returnPorts)
				if (port >= 0 && port < inputs)
					m_heard[m_position] = std::max(m_heard[m_position], std::abs(block.inputs[port][i]));
			if (m_position != m_click)
				continue;
			for (const int port : m_ports.sendPorts)
				if (port >= 0 && port < outputs)
					block.outputs[port][i] = g_clickLevel;
		}
		return m_position == m_heard.size();
	}

	std::optional<int64_t> DelayMeasurement::delay() const
	{
		const auto from = m_heard.begin() + static_cast<std::ptrdiff_t>(m_click);
		const auto loudest = std::max_element(from, m_heard.end());
		if (loudest == m_heard.end() || *loudest < g_quietest)
			return std::nullopt;
		return (loudest - from) - static_cast<int64_t>(m_roundTrip);
	}

	uint32_t AudioEngine::deviceRoundTrip() const
	{
		if (m_hardware)
			return m_hardware->latency();
		const audio::DeviceLatency latency = m_device->latency();
		return latency.input + latency.output;
	}

	std::shared_ptr<const ExternalEffectSetup> AudioEngine::externalSetup(const std::string& plugin) const
	{
		// A private render only has hardware to send to when it needs it (renderMixdown).
		const std::optional<std::string> name = externalEffectName(plugin);
		if (!name || (m_renderJob != nullptr && !m_hardware))
			return nullptr;
		const auto effect = m_externalEffects.find(*name);
		if (effect == m_externalEffects.end())
			return nullptr;
		auto setup = std::make_shared<ExternalEffectSetup>();
		setup->sendPorts =
			portIndices(effect->at("sendPorts"), m_hardware ? m_hardware->setup().outputPorts : m_outputPorts);
		setup->returnPorts =
			portIndices(effect->at("returnPorts"), m_hardware ? m_hardware->setup().inputPorts : m_inputPorts);
		const int64_t delay = std::llround(effect->at("delay").get<double>() * m_device->format().sampleRate / 1000.0);
		setup->latency = static_cast<uint32_t>(std::max<int64_t>(deviceRoundTrip() + delay, 0));
		return setup;
	}

	std::vector<ExternalEffect*> AudioEngine::externalSlots(const graph::GraphDesc& desc) const
	{
		std::vector<ExternalEffect*> slots;
		for (const graph::NodeDesc& node : desc.nodes)
		{
			if (node.kind != graph::NodeKind::PluginSlot || !node.processor)
				continue;
			const auto slot = std::static_pointer_cast<plugins::PluginSlot>(node.processor);
			auto* external = dynamic_cast<ExternalEffect*>(&slot->plugin());
			if (external == nullptr)
				continue;
			if (const auto effect = m_externalEffects.find(external->descriptor().name);
				effect != m_externalEffects.end())
				external->setGains(linear(*effect, "sendGain"), linear(*effect, "returnGain"));
			slots.push_back(external);
		}
		return slots;
	}

	void AudioEngine::processExternalSends(const audio::DeviceBlock& block, const Program& program) noexcept
	{
		const audio::DeviceFormat& format = m_device->format();
		if (m_hardware)
		{
			for (const ExternalEffect* effect : program.externalSlots)
				effect->addSends(
					m_hardware->sends(), static_cast<int>(m_hardware->setup().outputPorts.size()), block.frames);
			return;
		}
		DelayMeasurement* measurement = m_measurement.load(std::memory_order_acquire);
		if (measurement == nullptr)
		{
			for (const ExternalEffect* effect : program.externalSlots)
				effect->addSends(block.outputs, format.outputChannels, block.frames);
			return;
		}
		// The external effects are silent meanwhile, so that the click is what comes back.
		if (!measurement->process(block, format.inputChannels, format.outputChannels))
			return;
		measurement->done.store(true, std::memory_order_release);
		m_measurement.store(nullptr, std::memory_order_release); // last: the command thread may now free it
	}

	void AudioEngine::abortMeasurement()
	{
		DelayMeasurement* measurement = m_measurement.exchange(nullptr);
		if (measurement == nullptr)
			return;
		measurement->aborted = true;
		measurement->done.store(true, std::memory_order_release);
	}

	Json AudioEngine::externalEffects() const
	{
		std::set<std::string> used;
		forEachSlot(m_snapshots.latest(),
			[&used](ObjectId /*owner*/, const RenderSlot& slot)
			{
				if (std::optional<std::string> name = externalEffectName(slot.plugin))
					used.insert(std::move(*name));
			});
		const auto missing = [this](const Json& ports, const std::vector<std::string>& device)
		{
			Json names = Json::array();
			for (const Json& port : ports)
				if (const auto wanted = port.get<std::string>();
					m_device && !wanted.empty() && std::find(device.begin(), device.end(), wanted) == device.end())
					names.push_back(wanted);
			return names;
		};
		Json effects = Json::array();
		for (const auto& [name, effect] : m_settings.value(g_setting).items())
		{
			const Json entry = withMidiDevice(effect);
			Json listed = named(name, entry);
			listed["used"] = used.erase(name) != 0;
			listed["missingPorts"] = {{"send", missing(effect.at("sendPorts"), m_outputPorts)},
				{"return", missing(effect.at("returnPorts"), m_inputPorts)}};
			effects.push_back(std::move(listed));
		}
		Json favorites = Json::array();
		for (const auto& [name, effect] : m_settings.value(g_favorites).items())
			favorites.push_back(named(name, withMidiDevice(effect)));
		return {{"effects", std::move(effects)}, {"missing", used}, {"favorites", std::move(favorites)}};
	}

	void AudioEngine::registerExternalEffectCommands(Engine& engine)
	{
		Json effect = parametersSchema(true);
		effect["required"] = {"name", "sendPorts", "returnPorts", "delay", "sendGain", "returnGain", "midiDevice"};
		const Json result = {{"type", "object"}, {"properties", {{"effect", effect}}}, {"required", {"effect"}}};
		const std::string settings =
			"sendPorts and returnPorts have one device port name per channel (audio.ports: 1 for mono, 2 for stereo, "
			"up "
			"to 16), empty for a channel that uses none; the send plays on outputs, the return comes from inputs, and "
			"several effects and busses may share a port. delay is the hardware's own latency in milliseconds (-1000 "
			"to "
			"1000, externalEffect.measureDelay finds it), on top of the device's input and output latency, which is "
			"always compensated. sendGain and returnGain are in dB (-144 to 24). midiDevice is the installed MIDI "
			"device the effect is associated with, empty for none; Measure Delay opens its window. ";
		const auto change = [&engine](CommandContext& context, bool add)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			Json changed;
			engine.modifySetting(context, g_setting,
				[&](const Json& value)
				{
					require(value.contains(name) != add,
						(add ? "there is already an external effect " : "there is no external effect ") + name);
					Json effects = value;
					changed = add ? newEffect() : withMidiDevice(value.at(name));
					changed.update(context.parameters());
					changed.erase("name");
					effects[name] = changed;
					return effects;
				});
			return Json{{"effect", named(name, std::move(changed))}};
		};
		const auto remove = [&engine](CommandContext& context, const char* setting, const std::string& missing)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			engine.modifySetting(context, setting,
				[&](const Json& value)
				{
					require(value.contains(name), missing + name);
					Json effects = value;
					effects.erase(name);
					return effects;
				});
			return Json::object();
		};
		engine.registerCommand(
			{"externalEffect.add", 1,
				"Sets up an external effect (reference manual pp. 45-47), a hardware effect connected to the audio "
				"device, in the user setting audio.externalEffects. plugin.insert puts it into a slot as the plugin "
				"\"external:<name>\": the slot's audio goes out to the send ports and the return ports bring it back, "
				"and "
				"delay compensation covers the way. name must be new. Without ports it is stereo and silent. " +
					settings + "Emits settings.changed. Returns the effect.",
				parametersSchema(true), result, false},
			[change](CommandContext& context) { return change(context, true); });
		engine.registerCommand(
			{"externalEffect.set", 1,
				"Changes an external effect; what is left out stays. Slots that use it follow at once, also while "
				"playing: the gains glide, and other changes make the slot's connection again. " +
					settings + "Emits settings.changed. Returns the effect.",
				parametersSchema(true), result, false},
			[change](CommandContext& context) { return change(context, false); });
		engine.registerCommand(
			{"externalEffect.remove", 1,
				"Removes an external effect from the user setting audio.externalEffects. Slots that use it stay in "
				"their "
				"projects: they are unavailable and pass the audio on until an effect of that name is set up again. "
				"Emits settings.changed.",
				parametersSchema(false), {{"type", "object"}}, false},
			[remove](CommandContext& context) { return remove(context, g_setting, "there is no external effect "); });
		// Copies the named effect from one of the two settings into the other, over one of the same name there.
		const auto copy = [&engine](
							  CommandContext& context, const char* from, const char* to, const std::string& missing)
		{
			const auto name = context.parameters().at("name").get<std::string>();
			const Json effects = engine.setting(from);
			require(effects.contains(name), missing + name);
			const Json copiedEffect = withMidiDevice(effects.at(name));
			engine.modifySetting(context, to,
				[&](const Json& value)
				{
					Json copied = value;
					copied[name] = copiedEffect;
					return copied;
				});
			return Json{{"effect", named(name, copiedEffect)}};
		};
		engine.registerCommand(
			{"externalEffect.saveFavorite", 1,
				"Add Selected Effect to Favorites (reference manual pp. 50-51): keeps an external effect's settings as "
				"the favorite of its name, over the one there was, in the user setting audio.externalEffectFavorites. "
				"Changing or removing the effect leaves the favorite as it is. Emits settings.changed. Returns what "
				"was kept.",
				parametersSchema(false), result, false},
			[copy](CommandContext& context)
			{ return copy(context, g_setting, g_favorites, "there is no external effect "); });
		engine.registerCommand(
			{"externalEffect.applyFavorite", 1,
				"Recalls a favorite (externalEffect.saveFavorite, reference manual p. 51): sets the external effect of "
				"its name up with the favorite's settings, a new one or in place of what it has. Emits "
				"settings.changed. Returns the effect.",
				parametersSchema(false), result, false},
			[copy](CommandContext& context)
			{ return copy(context, g_favorites, g_setting, "there is no external effect favorite "); });
		engine.registerCommand(
			{"externalEffect.removeFavorite", 1,
				"Removes a favorite (externalEffect.saveFavorite); the external effect of its name stays. Emits "
				"settings.changed.",
				parametersSchema(false), {{"type", "object"}}, false},
			[remove](CommandContext& context)
			{ return remove(context, g_favorites, "there is no external effect favorite "); });
		Json listed = effect;
		listed["properties"]["used"] = {{"type", "boolean"}};
		listed["properties"]["missingPorts"] = {{"type", "object"},
			{"properties",
				{{"send", {{"type", "array"}, {"items", {{"type", "string"}}}}},
					{"return", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
			{"required", {"send", "return"}}};
		listed["required"].insert(listed["required"].end(), {"used", "missingPorts"});
		engine.registerCommand(
			{"externalEffect.list", 1,
				"The external effects that are set up, by name, each with its settings (externalEffect.add), used "
				"(whether a slot of the project has it) and missingPorts (the names of its send and return ports that "
				"the open audio device doesn't have, which stay silent). missing names the external effects that slots "
				"of "
				"the project use but that aren't set up on this computer: externalEffect.add with the name connects "
				"them again. favorites are the settings kept with externalEffect.saveFavorite, by name.",
				{{"type", "object"}, {"additionalProperties", false}},
				{{"type", "object"},
					{"properties",
						{{"effects", {{"type", "array"}, {"items", listed}}},
							{"missing", {{"type", "array"}, {"items", {{"type", "string"}}}}},
							{"favorites", {{"type", "array"}, {"items", effect}}}}},
					{"required", {"effects", "missing", "favorites"}}},
				true},
			[this](CommandContext&) { return externalEffects(); });
		engine.registerCommand(
			{"externalEffect.measureDelay", 1,
				"Measure Delay (reference manual p. 48): sends a click to the external effect, takes how much later "
				"than "
				"the device's own latency it comes back as the effect's delay and sets it (externalEffect.set). It "
				"takes "
				"about a second, in which all external effects are silent. The audio device must run, and the "
				"effect must let a click through. It is refused while an export, a freeze or a render in place plays "
				"through the external hardware. Emits externalEffect.measuring with the effect's name and its "
				"midiDevice when the measurement starts. Returns the job; its result is the effect, and it fails if "
				"nothing comes back.",
				parametersSchema(false),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				const Json& effects = m_settings.value(g_setting);
				require(effects.contains(name), "there is no external effect " + name);
				require(m_device != nullptr && m_device->running(), "the audio device isn't running");
				require(m_measurement.load(std::memory_order_acquire) == nullptr, "a delay is being measured already");
				ExternalEffectSetup ports;
				ports.sendPorts = portIndices(effects.at(name).at("sendPorts"), m_outputPorts);
				ports.returnPorts = portIndices(effects.at(name).at("returnPorts"), m_inputPorts);
				for (const std::vector<int>* side : {&ports.sendPorts, &ports.returnPorts})
					require(std::any_of(side->begin(), side->end(), [](int port) { return port >= 0; }),
						name + " has no " + (side == &ports.sendPorts ? "send" : "return") +
							" port on this audio device");
				const double sampleRate = m_device->format().sampleRate;
				const auto measurement =
					std::make_shared<DelayMeasurement>(std::move(ports), sampleRate, deviceRoundTrip());
				{
					const std::scoped_lock lock(m_hardwareAccess.mutex);
					require(m_hardwareAccess.render.load(std::memory_order_acquire) == nullptr,
						"a render plays through the external hardware");
					m_measurementOwner = measurement;
					m_measurement.store(measurement.get(), std::memory_order_release);
				}
				context.emit("externalEffect.measuring",
					{{"name", name}, {"midiDevice", effects.at(name).value("midiDevice", std::string())}});
				return engine.startJob("externalEffect.measureDelay",
					[measurement, name, sampleRate](JobContext& job)
					{
						while (!measurement->done.load(std::memory_order_acquire))
						{
							job.checkCancelled();
							std::this_thread::sleep_for(std::chrono::milliseconds(5));
						}
						require(!measurement->aborted, "the audio device stopped");
						const std::optional<int64_t> delay = measurement->delay();
						require(delay.has_value(), "no signal came back from " + name);
						return job.command("externalEffect.set",
							{{"name", name}, {"delay", static_cast<double>(*delay) * 1000.0 / sampleRate}});
					});
			});
	}
}
