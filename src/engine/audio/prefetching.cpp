// SPDX-License-Identifier: GPL-3.0-or-later
// Anticipative processing in the audio engine (#1866, docs/features/prefetch.md): which channels' inserts run ahead of
// the device, and the threads that process them.
#include "engine/audio/audioengine.h"
#include "engine/plugins/slotinstances.h"
#include "engine/settings/usersettings.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::array<graph::PrefetchLevel, 4> g_levels = {graph::PrefetchLevel::Low,
			graph::PrefetchLevel::Normal, graph::PrefetchLevel::High, graph::PrefetchLevel::Extra};

		// Whether an audio or instrument track's own settings let its source and inserts run ahead of the device: no
		// input that is heard, no MIDI input from a device, no channel or output bus that plays into it, which its
		// clips are lined up with, no modulator, whose sources may be live, and no automation of its sends or direct
		// routes, which the nodes behind the fader read from its source node in the same block.
		bool runsAhead(const RenderChannel& channel)
		{
			const bool chainable = channel.type == TrackType::Audio || channel.type == TrackType::Instrument;
			return chainable && channel.format != ChannelFormat::None && !channel.monitor && !channel.recordEnable &&
				!channel.midiThru && channel.midiPort == 0 && !channel.padThru &&
				channel.inputMix.kind == RenderTarget::Kind::None && channel.modulators.empty() &&
				std::none_of(channel.automation.begin(), channel.automation.end(),
					[](const RenderAutomationLane& lane)
					{
						return isSendAutomation(lane.target.type) ||
							lane.target.type == AutomationTargetType::DirectRoute;
					});
		}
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
		for (const auto& [channel, kept] : m_prefetchChains)
			if (kept.ahead || m_prefetch->queued(*kept.chain))
				queued.insert(channel);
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

		std::map<ObjectId, int> slotNodes;
		std::map<ObjectId, int> clipPlayers;
		for (size_t n = 0; n < desc.nodes.size(); ++n)
			if (desc.nodes[n].kind == graph::NodeKind::PluginSlot)
				slotNodes[desc.nodes[n].object] = static_cast<int>(n);
			else if (desc.nodes[n].kind == graph::NodeKind::ClipPlayer)
				clipPlayers[desc.nodes[n].object] = static_cast<int>(n);
		// The channels' source nodes and pre-fader slots, and which of them may run ahead.
		std::vector<int> chainOf(desc.nodes.size(), -1);
		std::vector<int> inputs; // per chain, how many nodes may play into its source: an input that isn't heard
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int fader = static_cast<int>(snapshot.busses.size() + i);
			const int source = sourceNode(channel.id);
			const bool instrument = channel.type == TrackType::Instrument;
			bool ahead = on && runsAhead(channel) && m_renderTaps.count(channel.id) == 0;
			// A hosted instrument is a plugin like an insert: its editor and an external instrument keep it live.
			if (instrument && channel.instrumentSlot)
				ahead = ahead && externalSetup(channel.instrumentSlot->plugin) == nullptr &&
					externalInstrumentSetup(channel.instrumentSlot->plugin) == nullptr &&
					m_prefetchEditors.count(channel.instrumentSlot->id) == 0;
			if (source == fader || source < 0 || (!ahead && queued.count(channel.id) == 0) ||
				(channel.type != TrackType::Audio && !instrument))
				continue;
			graph::PrefetchChainDesc chain;
			// A track that ran ahead before a channel or a bus played into it: its clips go on after what plays out.
			if (const auto player = clipPlayers.find(channel.id); player != clipPlayers.end())
				chain.nodes.push_back(player->second);
			chain.nodes.push_back(source);
			bool split = false;
			bool plugins = false;
			bool postFader = false;
			for (const RenderSlot& slot : channel.slots)
			{
				if (!slot.preFader)
				{
					// It gets its events from the source node in the same block.
					postFader = true;
					ahead = false;
					continue;
				}
				const int node = slotNodes.at(slot.id);
				chain.nodes.push_back(node);
				split = split || splitOutput(slot);
				plugins = plugins || desc.nodes[static_cast<size_t>(node)].processor != nullptr;
				// An external effect plays through the hardware, and what a user does in a plugin's editor is to be
				// heard at once.
				ahead = ahead && externalSetup(slot.plugin) == nullptr && m_prefetchEditors.count(slot.id) == 0;
			}
			// An instrument is what an instrument track runs ahead for, its inserts too; an empty one has nothing.
			const bool hasInstrument =
				instrument && (channel.instrumentSlot.has_value() || !channel.instrument.empty());
			const bool gain = plugins || hasInstrument;
			if (split || (!gain && queued.count(channel.id) == 0))
				continue;
			chain.ahead = ahead && gain;
			chain.channel = channel.id;
			for (const int node : chain.nodes)
				chainOf[static_cast<size_t>(node)] = static_cast<int>(desc.chains.size());
			inputs.push_back(channel.input >= 0 ? 1 : 0);

			const graph::NodeDesc& last = desc.nodes[static_cast<size_t>(chain.nodes.back())];
			const int channels = channelCount(last.output == ChannelFormat::None ? last.format : last.output);
			const auto kept = m_prefetchChains.find(channel.id);
			chain.chain = kept != m_prefetchChains.end() && kept->second.chain->channels == channels
				? kept->second.chain
				// ponytail: room for the highest level whichever is set, so that another one applies while playing;
				// 64 KB for a stereo channel at 48 kHz.
				: std::make_shared<graph::PrefetchChain>(
					  channels, prefetchFrames(graph::PrefetchLevel::Extra) + (2 * m_device->format().blockSize));
			chains[channel.id].chain = chain.chain;
			readers[channel.id] = {[stream = m_prefetch, read = chain.chain] { return stream->readTo(*read); },
				chain.chain->capacity, m_device->format().blockSize};
			const std::shared_ptr<ChannelState>& state = m_channelStates.at(channel.id);
			if (state->prefetchedEvents.capacity() == 0)
				state->prefetchedEvents = graph::EventBuffer(graph::g_maxEventsPerBlock);
			chain.made = std::shared_ptr<const graph::EventBuffer>(state, &state->faderEvents);
			chain.played = std::shared_ptr<graph::EventBuffer>(state, &state->prefetchedEvents);
			if (instrument)
			{
				const auto found = m_instruments.find(channel.id);
				if (found != m_instruments.end() && found->second.channel)
				{
					chain.instrumentMade = std::shared_ptr<const graph::EventBuffer>(
						found->second.channel, &found->second.channel->played());
					if (state->prefetchedPlayed.capacity() == 0)
						state->prefetchedPlayed = graph::EventBuffer(graph::g_maxEventsPerBlock);
					chain.instrumentPlayed = std::shared_ptr<graph::EventBuffer>(state, &state->prefetchedPlayed);
				}
			}
			if (postFader)
				chain.direct = std::shared_ptr<graph::EventBuffer>(state, &state->pluginEvents);
			if (auto* const strip = dynamic_cast<ChannelStrip*>(desc.nodes[static_cast<size_t>(fader)].processor.get()))
				strip->followsPrefetched();
			desc.chains.push_back(std::move(chain));
		}

		// A chain that anything else in the graph plays into, such as a side-chain source, or reads from is live.
		const auto chainAt = [&chainOf](int node) { return chainOf[static_cast<size_t>(node)]; };
		for (const graph::Connection& connection : desc.audio)
		{
			const int to = chainAt(connection.to);
			const int from = chainAt(connection.from);
			if (to >= 0 && from != to)
			{
				const auto index = static_cast<size_t>(to);
				if (connection.port >= 0 || connection.to != desc.chains[index].nodes.front() || --inputs[index] < 0)
					desc.chains[index].ahead = false;
			}
			if (from >= 0 && from != to && connection.from != desc.chains[static_cast<size_t>(from)].nodes.back())
				desc.chains[static_cast<size_t>(from)].ahead = false;
		}
		for (const graph::Connection& connection : desc.events)
			for (const int chain : {chainAt(connection.from), chainAt(connection.to)})
				if (chain >= 0)
					desc.chains[static_cast<size_t>(chain)].ahead = false;
		for (auto& [channel, kept] : chains)
		{
			kept.ahead = std::any_of(desc.chains.begin(), desc.chains.end(),
				[&kept = kept](const graph::PrefetchChainDesc& chain)
				{ return chain.ahead && chain.chain == kept.chain; });
			m_prefetchedChannels += kept.ahead ? 1 : 0;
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
