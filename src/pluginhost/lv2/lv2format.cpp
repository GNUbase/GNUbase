// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/lv2/lv2format.h"

#include "platform/log.h"
#include "pluginhost/lv2/lv2plugin.h"
#include "pluginhost/lv2/lv2world.h"

#include <lv2/atom/atom.h>
#include <lv2/midi/midi.h>

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::pluginhost
{
	namespace
	{
		// The LV2 classes that say more than what the ports do, and CLAP's names for them.
		constexpr std::array<std::pair<std::string_view, const char*>, 22> g_classes{
			{{LV2_CORE__AmplifierPlugin, "utility"}, {LV2_CORE__AnalyserPlugin, "analyzer"},
				{LV2_CORE__ChorusPlugin, "chorus"}, {LV2_CORE__CompressorPlugin, "compressor"},
				{LV2_CORE__DelayPlugin, "delay"}, {LV2_CORE__DistortionPlugin, "distortion"},
				{LV2_CORE__EQPlugin, "equalizer"}, {LV2_CORE__ParaEQPlugin, "equalizer"},
				{LV2_CORE__MultiEQPlugin, "equalizer"}, {LV2_CORE__ExpanderPlugin, "expander"},
				{LV2_CORE__FilterPlugin, "filter"}, {LV2_CORE__FlangerPlugin, "flanger"},
				{LV2_CORE__GatePlugin, "gate"}, {LV2_CORE__LimiterPlugin, "limiter"}, {LV2_CORE__MixerPlugin, "mixing"},
				{LV2_CORE__PhaserPlugin, "phaser"}, {LV2_CORE__PitchPlugin, "pitch-shifter"},
				{LV2_CORE__ReverbPlugin, "reverb"}, {LV2_CORE__SimulatorPlugin, "distortion"},
				{LV2_CORE__SpatialPlugin, "surround"}, {LV2_CORE__SpectralPlugin, "frequency-shifter"},
				{LV2_CORE__UtilityPlugin, "utility"}}};

		// What a plugin is, in CLAP's feature names: from its LV2 classes, and from its ports for those that are only a
		// "Plugin".
		std::vector<std::string> featuresOf(const lv2::Bundle& bundle, const LilvPlugin* plugin)
		{
			const lv2::Node input = bundle.uri(LV2_CORE__InputPort);
			const lv2::Node output = bundle.uri(LV2_CORE__OutputPort);
			const lv2::Node audio = bundle.uri(LV2_CORE__AudioPort);
			const lv2::Node atom = bundle.uri(LV2_ATOM__AtomPort);
			const lv2::Node midi = bundle.uri(LV2_MIDI__MidiEvent);
			const uint32_t audioIn = lilv_plugin_get_num_ports_of_class(plugin, audio.get(), input.get(), nullptr);
			const uint32_t audioOut = lilv_plugin_get_num_ports_of_class(plugin, audio.get(), output.get(), nullptr);
			bool midiIn = false;
			bool midiOut = false;
			for (uint32_t i = 0; i < lilv_plugin_get_num_ports(plugin); ++i)
			{
				const LilvPort* const port = lilv_plugin_get_port_by_index(plugin, i);
				if (lilv_port_is_a(plugin, port, atom.get()) && lilv_port_supports_event(plugin, port, midi.get()))
					(lilv_port_is_a(plugin, port, input.get()) ? midiIn : midiOut) = true;
			}

			bool instrument = midiIn && audioOut > 0 && audioIn == 0;
			std::vector<std::string> features(1);
			LilvNodes* const types =
				lilv_plugin_get_value(plugin, bundle.uri("http://www.w3.org/1999/02/22-rdf-syntax-ns#type").get());
			LILV_FOREACH(nodes, i, types)
			{
				const std::string type = lv2::textOf(lilv_nodes_get(types, i));
				instrument = instrument || type == LV2_CORE__InstrumentPlugin;
				for (const auto& [uri, feature] : g_classes)
					if (type == uri)
						features.emplace_back(feature);
			}
			lilv_nodes_free(types);
			features.front() = "audio-effect";
			if (instrument)
				features.front() = "instrument";
			else if (midiOut && audioOut == 0)
				features.front() = "note-effect";
			return features;
		}

		int numberOf(const lv2::Bundle& bundle, const LilvPlugin* plugin, const char* predicate)
		{
			const lv2::Node node = lv2::takeNode(lilv_plugin_get_value(plugin, bundle.uri(predicate).get()));
			return node && lilv_node_is_int(node.get()) ? lilv_node_as_int(node.get()) : 0;
		}

		class Lv2Factory final : public plugin::Factory
		{
		public:
			explicit Lv2Factory(const std::string& path) : m_bundle(std::make_shared<lv2::Bundle>(path))
			{
				const LilvPlugins* const plugins = m_bundle->plugins();
				LILV_FOREACH(plugins, i, plugins)
				{
					const LilvPlugin* const plugin = lilv_plugins_get(plugins, i);
					plugin::Descriptor descriptor;
					descriptor.formatId = lv2::textOf(lilv_plugin_get_uri(plugin));
					// A bundle may have many plugins, so one that can't run doesn't keep the others out.
					if (const std::string missing = lv2::Lv2Plugin::missingFeature(plugin); !missing.empty())
					{
						logging::warning(
							"The LV2 plugin {} needs {}, which GNUbase doesn't have", descriptor.formatId, missing);
						continue;
					}
					descriptor.id = "lv2:" + descriptor.formatId;
					descriptor.format = "lv2";
					descriptor.name = lv2::takeText(lilv_plugin_get_name(plugin));
					descriptor.vendor = lv2::takeText(lilv_plugin_get_author_name(plugin));
					descriptor.version = std::to_string(numberOf(*m_bundle, plugin, LV2_CORE__minorVersion)) + "." +
						std::to_string(numberOf(*m_bundle, plugin, LV2_CORE__microVersion));
					descriptor.features = featuresOf(*m_bundle, plugin);
					m_plugins.push_back(plugin);
					m_descriptors.push_back(std::move(descriptor));
				}
			}

			size_t count() const override { return m_descriptors.size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }

			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& host) override
			{
				for (size_t i = 0; i < m_descriptors.size(); ++i)
					if (m_descriptors[i].id == id)
						return std::make_unique<lv2::Lv2Plugin>(m_bundle, m_plugins[i], m_descriptors[i], host);
				return nullptr;
			}

		private:
			std::shared_ptr<lv2::Bundle> m_bundle;
			std::vector<const LilvPlugin*> m_plugins;
			std::vector<plugin::Descriptor> m_descriptors;
		};

		class Lv2Format final : public Format
		{
		public:
			std::string_view name() const override { return "lv2"; }

			bool handles(std::string_view path) const override
			{
				constexpr std::string_view extension = ".lv2";
				return path.size() > extension.size() && path.substr(path.size() - extension.size()) == extension;
			}

			std::unique_ptr<plugin::Factory> load(const std::string& path) override
			{
				return std::make_unique<Lv2Factory>(path);
			}
		};
	}

	std::unique_ptr<Format> makeLv2Format()
	{
		return std::make_unique<Lv2Format>();
	}
}
