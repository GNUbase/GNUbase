// SPDX-License-Identifier: GPL-3.0-or-later
// Anticipative processing in the audio engine (#1866, #3209, docs/features/prefetch.md): which channels, groups,
// effect channels and busses run ahead of the device, and the threads that process them.
#include "engine/audio/audioengine.h"
#include "engine/document/stripparameters.h"
#include "engine/plugins/slotinstances.h"
#include "engine/settings/usersettings.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::array<graph::PrefetchLevel, 4> g_levels = {graph::PrefetchLevel::Low,
			graph::PrefetchLevel::Normal, graph::PrefetchLevel::High, graph::PrefetchLevel::Extra};

		// What a node outputs: the processor's own format if it widens it, else the node's format.
		int outputChannels(const graph::NodeDesc& node)
		{
			return channelCount(node.output == ChannelFormat::None ? node.format : node.output);
		}

		// Whether a channel's decoder turns the sound field by the listener's head, which is live input, or a lane can
		// turn that on.
		bool followsHead(const RenderChannel& channel)
		{
			if (channel.panner != Panner::Decoder)
				return false;
			if (channel.sections.surround.decoderHeadTracking > 0.0)
				return true;
			return std::any_of(channel.automation.begin(), channel.automation.end(),
				[](const RenderAutomationLane& lane)
				{
					return lane.target.type == AutomationTargetType::Strip &&
						lane.target.parameter == StripParameter::DecoderHeadTracking &&
						std::any_of(lane.points.begin(), lane.points.end(),
							[](const RenderAutomationPoint& point) { return point.value > 0.0; });
				});
		}

		// Whether a channel's own settings let it, its strip and its sends run ahead of the device: no input that is
		// heard, no MIDI input from a device, no channel or output bus that plays into it, which its clips are lined
		// up with, no modulator, whose sources may be live, no automation of its sends or direct routes, no drum sound
		// that plays to a MIDI output port, whose events the audio thread reads after the graph, and no decoder that
		// follows the head.
		bool runsAhead(const RenderChannel& channel)
		{
			const bool chainable = channel.type == TrackType::Audio || channel.type == TrackType::Instrument ||
				channel.type == TrackType::Group || channel.type == TrackType::Effect ||
				channel.type == TrackType::Folder;
			return chainable && channel.format != ChannelFormat::None && !channel.monitor && !channel.recordEnable &&
				!channel.midiThru && channel.midiPort == 0 && !channel.padThru && !followsHead(channel) &&
				channel.inputMix.kind == RenderTarget::Kind::None && channel.modulators.empty() &&
				std::none_of(channel.soundOutputs.begin(), channel.soundOutputs.end(),
					[](const std::string& output) { return isPortSoundOutput(output); }) &&
				std::none_of(channel.automation.begin(), channel.automation.end(),
					[](const RenderAutomationLane& lane)
					{
						return isSendAutomation(lane.target.type) ||
							lane.target.type == AutomationTargetType::DirectRoute;
					});
		}

		// Publishes a chain's meters when its blocks play (#3209).
		class ChannelMeterSink : public graph::MeterSink
		{
		public:
			ChannelMeterSink(std::shared_ptr<ChannelState> state, size_t blocks)
				: m_state(std::move(state)), m_entries(blocks)
			{
			}

			MeterPublication* beginMeters(uint64_t frame, uint64_t& slot) noexcept override
			{
				slot = m_head.load(std::memory_order_relaxed);
				Entry& entry = m_entries[static_cast<size_t>(slot % m_entries.size())];
				entry.frame = frame;
				entry.publication = MeterPublication{};
				return &entry.publication;
			}

			void endMeters(uint64_t slot) noexcept override { m_head.store(slot + 1, std::memory_order_release); }

			void publishMeters(uint64_t end) noexcept override
			{
				const uint64_t written = m_head.load(std::memory_order_acquire);
				while (m_tail < written)
				{
					const Entry& entry = m_entries[static_cast<size_t>(m_tail % m_entries.size())];
					if (entry.frame >= end)
						break;
					publish(entry.publication);
					++m_tail;
				}
			}

			void restartMeters() noexcept override
			{
				m_tail = m_head.load(std::memory_order_acquire);
				m_state->meter.restart();
				m_state->sections.reductions().restart();
				m_state->midiQuiet = uint64_t{1} << 40U;
				m_state->midiActivity.store(false, std::memory_order_relaxed);
			}

		private:
			struct Entry
			{
				uint64_t frame = 0;
				MeterPublication publication;
			};

			void publish(const MeterPublication& publication) noexcept
			{
				if (publication.levelMeasured)
					m_state->meter.publish(publication.level);
				if (publication.reductionsMeasured)
					m_state->sections.reductions().publish(publication.reductions);
				if (publication.midiActivityMeasured)
					m_state->midiActivity.store(publication.midiActivity, std::memory_order_relaxed);
			}

			std::shared_ptr<ChannelState> m_state;
			std::vector<Entry> m_entries;
			std::atomic<uint64_t> m_head{0}; // prefetch thread writes, audio thread reads
			uint64_t m_tail = 0;             // audio thread
		};

		// One channel, bus or the click that may run ahead, with its nodes and what keeps it in the device's block.
		struct Unit
		{
			ObjectId key = 0; // channel or bus id, 0 for the click
			std::vector<int> nodes;
			int mainNode = -1;
			bool isChannel = false;
			bool instrument = false;
			bool postFader = false;
			bool gain = false;
			bool eligible = false;
			bool queued = false;
			bool blocked = false;
			bool ahead = false;
			std::set<int> deps; // units whose outputs it reads
		};
	}

	std::optional<graph::PrefetchLevel> AudioEngine::prefetchLevel() const
	{
		if (m_renderJob != nullptr)
			return std::nullopt; // a private engine that renders offline
		const std::string wanted = m_settings.get(settings::g_audioPrefetch);
		for (const graph::PrefetchLevel level : g_levels)
			if (wanted == graph::toString(level))
				return level;
		return std::nullopt;
	}

	uint32_t AudioEngine::prefetchFrames(graph::PrefetchLevel level) const
	{
		const double rate = m_device ? m_device->format().sampleRate : m_snapshots.latest().sampleRate;
		// With less than two blocks of the device a thread would never be done with one before the device needs it.
		return std::max(
			graph::prefetchFor(level, rate).latency(), m_device ? 2 * m_device->format().blockSize : uint32_t{0});
	}

	void AudioEngine::applyPrefetch(bool running)
	{
		m_prefetchLevel = prefetchLevel();
		m_prefetch->setLead(m_prefetchLevel ? prefetchFrames(*m_prefetchLevel) : 0);
		if (!running || !m_prefetchLevel || !m_device)
		{
			m_prefetchThreads.reset(); // the chains play out what ran ahead and go on in the device's blocks
			return;
		}
		if (m_prefetchThreads)
			return;
		const audio::DeviceFormat& format = m_device->format();
		try
		{
			m_prefetchThreads = std::make_unique<graph::PrefetchThreads>(
				*m_prefetch, plannedThreads(), format.blockSize / format.sampleRate);
		}
		catch (const std::system_error& error)
		{
			logging::warning("Could not start the threads that process ahead of the device: {}", error.what());
		}
	}

	void AudioEngine::stopPrefetching()
	{
		m_prefetchThreads.reset();
		m_prefetch->detach();
		if (m_programs)
			m_programs->release();
		m_playback.endBlock();
	}

	std::set<ObjectId> AudioEngine::queuedChains() const
	{
		std::set<ObjectId> queued;
		for (const auto& [key, kept] : m_prefetchChains)
			if (kept.ahead || m_prefetch->queued(*kept.chain))
				queued.insert(key);
		return queued;
	}

	void AudioEngine::attachPrefetch(
		const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::set<ObjectId>& queued)
	{
		std::map<ObjectId, KeptChain> chains;
		std::map<ObjectId, Playback::ReadAhead> readers;
		m_prefetchedChannels = 0;
		// The input meter measures in the source node, which would show ahead of what is heard.
		const bool on = prefetchLevel().has_value() && m_meterPosition != MeterPosition::Input;
		m_prefetchEditors = on && m_slots ? m_slots->openEditors() : std::set<uint64_t>();
		if (!on && queued.empty())
		{
			m_prefetchChains.clear();
			m_playback.setReadAhead({});
			return;
		}

		// The nodes each channel, bus or the click plays into the graph, before dependencies are resolved.
		std::map<ObjectId, int> slotNodes;
		std::map<ObjectId, int> channelSources;
		std::map<ObjectId, int> clipPlayers;
		std::map<ObjectId, int> stripNodes;
		std::map<ObjectId, int> busSources;
		std::map<ObjectId, int> busFaders;
		std::map<ObjectId, std::vector<int>> sendNodes;
		std::map<ObjectId, std::vector<int>> cueSendNodes;
		int clickNode = -1;
		for (size_t n = 0; n < desc.nodes.size(); ++n)
		{
			const graph::NodeDesc& node = desc.nodes[n];
			switch (node.kind)
			{
			case graph::NodeKind::PluginSlot:
				slotNodes[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::ChannelSource:
				channelSources[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::ClipPlayer:
				clipPlayers[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::StripModules:
				stripNodes[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::BusSource:
				busSources[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::BusFader:
				busFaders[node.object] = static_cast<int>(n);
				break;
			case graph::NodeKind::Send:
				sendNodes[node.object].push_back(static_cast<int>(n));
				break;
			case graph::NodeKind::CueSend:
				cueSendNodes[node.object].push_back(static_cast<int>(n));
				break;
			case graph::NodeKind::Builtin:
				if (node.processor != nullptr && node.processor.get() == m_metronome.get())
					clickNode = static_cast<int>(n);
				break;
			default:
				break;
			}
		}
		// Each node's stable identity among its kind and object, for the rings of extra outputs across graphs.
		std::map<std::pair<graph::NodeKind, ObjectId>, uint32_t> ordinals;
		std::vector<uint64_t> identities(desc.nodes.size(), 0);
		for (size_t n = 0; n < desc.nodes.size(); ++n)
		{
			const graph::NodeDesc& node = desc.nodes[n];
			uint64_t identity = node.identity;
			if (identity == graph::g_autoIdentity)
				identity = ordinals.try_emplace({node.kind, node.object}, 0).first->second++;
			identities[n] = identity;
		}

		std::vector<Unit> units;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			if (channel.type != TrackType::Audio && channel.type != TrackType::Instrument &&
				channel.type != TrackType::Group && channel.type != TrackType::Effect &&
				channel.type != TrackType::Folder)
				continue;
			if (channel.format == ChannelFormat::None)
				continue;
			Unit unit;
			unit.key = channel.id;
			unit.isChannel = true;
			unit.instrument = channel.type == TrackType::Instrument;
			if (const auto player = clipPlayers.find(channel.id); player != clipPlayers.end())
				unit.nodes.push_back(player->second);
			if (const auto source = channelSources.find(channel.id); source != channelSources.end())
				unit.nodes.push_back(source->second);
			if (const auto modules = stripNodes.find(unit.key); modules != stripNodes.end())
				unit.nodes.push_back(modules->second);
			bool split = false;
			bool plugins = false;
			for (const RenderSlot& slot : channel.slots)
			{
				if (!slot.preFader)
				{
					unit.postFader = true;
					continue;
				}
				const auto node = slotNodes.find(slot.id);
				if (node == slotNodes.end())
					continue;
				unit.nodes.push_back(node->second);
				split = split || splitOutput(slot);
				plugins = plugins || desc.nodes[static_cast<size_t>(node->second)].processor != nullptr;
			}
			if (split)
				continue;
			const int channelNode = static_cast<int>(snapshot.busses.size() + i);
			if (channelNode < 0 || channelNode >= static_cast<int>(desc.nodes.size()))
				continue;
			unit.nodes.push_back(channelNode);
			unit.mainNode = channelNode;
			if (const auto sends = sendNodes.find(channel.id); sends != sendNodes.end())
				unit.nodes.insert(unit.nodes.end(), sends->second.begin(), sends->second.end());
			if (const auto cues = cueSendNodes.find(channel.id); cues != cueSendNodes.end())
				unit.nodes.insert(unit.nodes.end(), cues->second.begin(), cues->second.end());
			const bool hasInstrument =
				unit.instrument && (channel.instrumentSlot.has_value() || !channel.instrument.empty());
			unit.gain = plugins || hasInstrument;
			bool eligible = on && runsAhead(channel) && m_renderTaps.count(channel.id) == 0 && !unit.postFader &&
				!switchesDirectRoutes(channel);
			for (const RenderSlot& slot : channel.slots)
				if (slot.preFader)
					eligible =
						eligible && externalSetup(slot.plugin) == nullptr && m_prefetchEditors.count(slot.id) == 0;
			if (unit.instrument && channel.instrumentSlot)
				eligible = eligible && externalSetup(channel.instrumentSlot->plugin) == nullptr &&
					externalInstrumentSetup(channel.instrumentSlot->plugin) == nullptr &&
					m_prefetchEditors.count(channel.instrumentSlot->id) == 0;
			unit.eligible = eligible;
			unit.queued = queued.count(channel.id) != 0;
			if (unit.eligible || unit.queued)
				units.push_back(std::move(unit));
		}
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
		{
			const RenderBus& bus = snapshot.busses[b];
			if (bus.direction != BusDirection::Output)
				continue;
			Unit unit;
			unit.key = bus.id;
			if (const auto source = busSources.find(bus.id); source != busSources.end())
				unit.nodes.push_back(source->second);
			if (const auto modules = stripNodes.find(unit.key); modules != stripNodes.end())
				unit.nodes.push_back(modules->second);
			bool split = false;
			bool gain = false;
			for (const RenderSlot& slot : bus.slots)
			{
				const auto node = slotNodes.find(slot.id);
				if (node == slotNodes.end())
					continue;
				unit.nodes.push_back(node->second);
				split = split || splitOutput(slot);
				gain = gain || desc.nodes[static_cast<size_t>(node->second)].processor != nullptr;
			}
			if (split)
				continue;
			if (const auto fader = busFaders.find(bus.id); fader != busFaders.end())
				unit.nodes.push_back(fader->second);
			const int busNode = static_cast<int>(b);
			unit.nodes.push_back(busNode);
			unit.mainNode = busNode;
			unit.gain = gain;
			bool eligible = on && m_renderTaps.count(bus.id) == 0 && !automatesDirectRoutes(bus.automation);
			for (const RenderSlot& slot : bus.slots)
				eligible = eligible && externalSetup(slot.plugin) == nullptr && m_prefetchEditors.count(slot.id) == 0;
			unit.eligible = eligible;
			unit.queued = queued.count(bus.id) != 0;
			if (unit.eligible || unit.queued)
				units.push_back(std::move(unit));
		}
		if (clickNode >= 0)
		{
			Unit unit;
			unit.key = 0;
			unit.nodes.push_back(clickNode);
			unit.mainNode = clickNode;
			// The audio thread reads the click's events for a port after the graph (sendToPorts).
			const metronome::MetronomeSettings& click = clickSettings(snapshot);
			unit.eligible = on && (!click.midi || click.port.empty());
			unit.queued = queued.count(0) != 0;
			if (unit.eligible || unit.queued)
				units.push_back(std::move(unit));
		}

		std::vector<int> nodeUnit(desc.nodes.size(), -1);
		for (size_t u = 0; u < units.size(); ++u)
		{
			Unit& unit = units[u];
			std::sort(unit.nodes.begin(), unit.nodes.end());
			unit.nodes.erase(std::unique(unit.nodes.begin(), unit.nodes.end()), unit.nodes.end());
			for (const int node : unit.nodes)
				if (node >= 0 && node < static_cast<int>(nodeUnit.size()))
					nodeUnit[static_cast<size_t>(node)] = static_cast<int>(u);
		}
		const auto unitOf = [&nodeUnit](int node)
		{ return node >= 0 && node < static_cast<int>(nodeUnit.size()) ? nodeUnit[static_cast<size_t>(node)] : -1; };
		std::vector<std::set<int>> boundary(units.size());
		std::vector<ObjectId> destination(desc.nodes.size(), 0);
		std::vector<int> destinationPort(desc.nodes.size(), -1);
		for (const graph::Connection& connection : desc.audio)
		{
			const int from = unitOf(connection.from);
			const int to = unitOf(connection.to);
			if (from >= 0 && to != from)
				boundary[static_cast<size_t>(from)].insert(connection.from);
			if (from >= 0 && connection.to >= 0 && connection.to < static_cast<int>(desc.nodes.size()))
			{
				destination[static_cast<size_t>(connection.from)] =
					desc.nodes[static_cast<size_t>(connection.to)].object;
				destinationPort[static_cast<size_t>(connection.from)] = connection.port;
			}
			if (to < 0 || from == to || connection.liveInput)
				continue;
			Unit& unit = units[static_cast<size_t>(to)];
			if (connection.port >= 0 || from < 0)
			{
				unit.blocked = true; // a side-chain input or audio from a live node
				continue;
			}
			unit.deps.insert(from);
		}
		for (const graph::Connection& connection : desc.events)
		{
			const int from = unitOf(connection.from);
			const int to = unitOf(connection.to);
			if (from >= 0 && from != to)
				units[static_cast<size_t>(from)].blocked = true;
			if (to >= 0 && to != from)
				units[static_cast<size_t>(to)].blocked = true;
		}
		// A unit can run ahead when it is eligible, nothing live feeds it, and every unit it reads can run ahead.
		std::vector<bool> can(units.size(), false);
		for (size_t u = 0; u < units.size(); ++u)
			can[u] = units[u].eligible && !units[u].blocked;
		for (bool changed = true; changed;)
		{
			changed = false;
			for (size_t u = 0; u < units.size(); ++u)
			{
				if (!can[u])
					continue;
				for (const int dep : units[u].deps)
					if (dep < 0 || dep >= static_cast<int>(can.size()) || !can[static_cast<size_t>(dep)])
					{
						can[u] = false;
						changed = true;
						break;
					}
			}
		}
		// Only units with something to process start running ahead; the units that feed them run ahead with them.
		std::vector<bool> needed(units.size(), false);
		std::vector<int> pending;
		for (size_t u = 0; u < units.size(); ++u)
			if (can[u] && units[u].gain)
			{
				needed[u] = true;
				pending.push_back(static_cast<int>(u));
			}
		while (!pending.empty())
		{
			const int u = pending.back();
			pending.pop_back();
			for (const int dep : units[static_cast<size_t>(u)].deps)
				if (dep >= 0 && dep < static_cast<int>(can.size()) && can[static_cast<size_t>(dep)] &&
					!needed[static_cast<size_t>(dep)])
				{
					needed[static_cast<size_t>(dep)] = true;
					pending.push_back(dep);
				}
		}
		for (size_t u = 0; u < units.size(); ++u)
			units[u].ahead = can[u] && needed[u];

		const uint32_t capacity = prefetchFrames(graph::PrefetchLevel::Extra) + (2 * m_device->format().blockSize);
		const uint32_t meterBlocks = (capacity / m_device->format().blockSize) + 2;
		for (size_t u = 0; u < units.size(); ++u)
		{
			const Unit& unit = units[u];
			if (!unit.ahead && !unit.queued)
				continue;
			if (unit.mainNode < 0 || unit.nodes.empty())
				continue;
			const int mainChannels = outputChannels(desc.nodes[static_cast<size_t>(unit.mainNode)]);
			const auto old = m_prefetchChains.find(unit.key);
			const bool reuse = old != m_prefetchChains.end() && old->second.chain != nullptr &&
				old->second.chain->main.channels == mainChannels;
			const std::shared_ptr<graph::PrefetchChain> state =
				reuse ? old->second.chain : std::make_shared<graph::PrefetchChain>(mainChannels, capacity);
			std::shared_ptr<ChannelState> meterState;
			if (unit.key != 0)
				if (const auto channelState = m_channelStates.find(unit.key); channelState != m_channelStates.end())
					meterState = channelState->second;
			graph::PrefetchChainDesc chain;
			chain.nodes = unit.nodes;
			chain.chain = state;
			chain.ahead = unit.ahead;
			chain.channel = unit.key;
			if (meterState != nullptr)
			{
				if (reuse && old->second.meterState == meterState && old->second.meters != nullptr)
					chain.meters = old->second.meters;
				else
					chain.meters = std::make_shared<ChannelMeterSink>(meterState, meterBlocks);
			}
			chain.outputs.push_back({unit.mainNode, std::shared_ptr<graph::PrefetchRing>(state, &state->main)});
			// Every node that other nodes read outside this chain has a ring of its own.
			std::map<RingKey, std::shared_ptr<graph::PrefetchRing>> keptRings;
			std::map<std::pair<ObjectId, int>, uint64_t> sideChainCounts;
			for (const int node : boundary[u])
			{
				if (node == unit.mainNode)
					continue;
				const graph::NodeDesc& nodeDesc = desc.nodes[static_cast<size_t>(node)];
				uint32_t role = 3;
				uint64_t number = identities[static_cast<size_t>(node)];
				ObjectId target = 0;
				int port = -1;
				if (nodeDesc.kind == graph::NodeKind::Send)
				{
					role = 1;
					target = destination[static_cast<size_t>(node)];
					port = destinationPort[static_cast<size_t>(node)];
					if (number >= g_maxSends && number < 3 * g_maxSends)
						number = (number - g_maxSends) / 2; // the send whose node glides out
					else if (number >= 3 * g_maxSends)
						number = (3 * static_cast<uint64_t>(g_maxSends)) + sideChainCounts[{target, port}]++;
				}
				else if (nodeDesc.kind == graph::NodeKind::CueSend)
				{
					role = 2;
					target = destination[static_cast<size_t>(node)];
					port = destinationPort[static_cast<size_t>(node)];
				}
				const RingKey key{role, unit.key, target, port, number};
				const int channels = outputChannels(nodeDesc);
				std::shared_ptr<graph::PrefetchRing> ring;
				if (reuse)
				{
					const auto found = old->second.rings.find(key);
					if (found != old->second.rings.end() && found->second != nullptr &&
						found->second->channels == channels)
						ring = found->second;
				}
				if (!ring)
					ring = std::make_shared<graph::PrefetchRing>(channels, capacity);
				chain.outputs.push_back({node, ring});
				keptRings[key] = ring;
			}
			if (unit.isChannel)
			{
				const std::shared_ptr<ChannelState>& channelState = m_channelStates.at(unit.key);
				if (unit.postFader)
					chain.direct = std::shared_ptr<graph::EventBuffer>(channelState, &channelState->pluginEvents);
				if (unit.instrument)
				{
					const auto found = m_instruments.find(unit.key);
					if (found != m_instruments.end() && found->second.channel)
					{
						chain.instrumentMade = std::shared_ptr<const graph::EventBuffer>(
							found->second.channel, &found->second.channel->played());
						if (channelState->prefetchedPlayed.capacity() == 0)
							channelState->prefetchedPlayed = graph::EventBuffer(graph::g_maxEventsPerBlock);
						chain.instrumentPlayed =
							std::shared_ptr<graph::EventBuffer>(channelState, &channelState->prefetchedPlayed);
					}
				}
				readers[unit.key] = {[stream = m_prefetch, read = state] { return stream->readTo(*read); }, capacity,
					m_device->format().blockSize};
			}
			KeptChain kept;
			kept.chain = state;
			kept.rings = std::move(keptRings);
			kept.meters = chain.meters;
			kept.meterState = meterState;
			kept.ahead = unit.ahead;
			desc.chains.push_back(std::move(chain));
			chains[unit.key] = std::move(kept);
			if (unit.ahead && unit.key != 0)
				++m_prefetchedChannels;
		}
		if (!desc.chains.empty())
			desc.stream = m_prefetch;
		m_prefetchChains = std::move(chains);
		m_playback.setReadAhead(std::move(readers));
	}

	Json AudioEngine::prefetchStatus() const
	{
		const std::optional<graph::PrefetchLevel> level = prefetchLevel();
		Json latencies = Json::object();
		for (const graph::PrefetchLevel each : g_levels)
			latencies[graph::toString(each)] = prefetchFrames(each);
		return {{"level", level ? graph::toString(*level) : "off"}, {"latency", level ? prefetchFrames(*level) : 0},
			{"channels", level && m_device ? m_prefetchedChannels : 0}, {"dropouts", m_prefetch->dropouts()},
			{"latencies", std::move(latencies)}};
	}
}
