// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/graph/graph.h"

#include "engine/document/rendersnapshot.h"
#include "platform/log.h"
#include "platform/rt/denormals.h"
#include "platform/rt/mpmcqueue.h"
#include "platform/rt/realtime.h"
#include "platform/rt/workerpool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>

namespace gnubase::engine::graph
{
	const char* toString(NodeKind kind)
	{
		switch (kind)
		{
		case NodeKind::InputBus:
			return "inputBus";
		case NodeKind::OutputBus:
			return "outputBus";
		case NodeKind::Channel:
			return "channel";
		case NodeKind::ChannelSource:
			return "channelSource";
		case NodeKind::Builtin:
			return "builtin";
		case NodeKind::PluginSlot:
			return "pluginSlot";
		case NodeKind::ListenBus:
			return "listenBus";
		case NodeKind::Listen:
			return "listen";
		case NodeKind::Send:
			return "send";
		case NodeKind::CueSend:
			return "cueSend";
		case NodeKind::MidiSend:
			return "midiSend";
		case NodeKind::SoundOutput:
			return "soundOutput";
		case NodeKind::LayerInput:
			return "layerInput";
		case NodeKind::VcaMeter:
			return "vcaMeter";
		case NodeKind::DirectRoute:
			return "directRoute";
		case NodeKind::BusSource:
			return "busSource";
		case NodeKind::BusFader:
			return "busFader";
		case NodeKind::ClickBus:
			return "clickBus";
		case NodeKind::ClipPlayer:
			return "clipPlayer";
		case NodeKind::StripModules:
			return "stripModules";
		}
		return "unknown";
	}

	GraphDesc describe(const RenderSnapshot& snapshot, const std::vector<ObjectId>& fading,
		const std::vector<FadingSend>& fadingSends, bool listenPreFader, const std::set<ObjectId>& sources)
	{
		GraphDesc graph;
		for (const RenderBus& bus : snapshot.busses)
		{
			graph.nodes.push_back({bus.direction == BusDirection::Input ? NodeKind::InputBus : NodeKind::OutputBus,
				bus.id, bus.format, nullptr});
			// Only the output busses that nothing takes in play on the device, as in the engine's hardware routing.
			graph.nodes.back().toDevice =
				bus.direction == BusDirection::Output && bus.parent < 0 && bus.parentChannel == 0;
			graph.nodes.back().deviceInput = bus.direction == BusDirection::Input && bus.parent < 0 && !hasSource(bus);
		}
		const int firstChannel = static_cast<int>(snapshot.busses.size());
		for (const RenderChannel& channel : snapshot.channels)
			graph.nodes.push_back({NodeKind::Channel, channel.id, channel.format, nullptr, channel.panned});
		graph.centerGain = panGains(snapshot.panLaw, 0.0).first;
		std::map<ObjectId, int> slotNodes; // a slot's node, for its side-chain sources (#74)
		// The nodes of the strips that come before the insert slots; another strip's is its channel's or bus's own, or
		// a bus's fader node.
		std::map<ObjectId, int> stripNodes;
		// A bus with plugin slots (#2911) or side-chain sources of its strip (#3370), child busses too: its source
		// node, its pre-fader slot nodes, then with post-fader slots its fader node and those, and its own node at the
		// end. What plays into the bus reaches its first node.
		std::vector<int> busEntry(snapshot.busses.size());
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
		{
			const RenderBus& bus = snapshot.busses[i];
			busEntry[i] = static_cast<int>(i);
			if (!hasSource(bus))
				continue;
			int previous = -1;
			const auto add = [&](NodeKind kind, ObjectId object)
			{
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({kind, object, bus.format, nullptr});
				graph.nodes.back().toDevice = graph.nodes[i].toDevice;
				if (kind == NodeKind::BusSource)
					graph.nodes.back().deviceInput = bus.direction == BusDirection::Input && bus.parent < 0;
				if (previous >= 0)
					graph.audio.push_back({previous, node});
				previous = node;
				return node;
			};
			busEntry[i] = add(NodeKind::BusSource, bus.id);
			if (stripBeforeInserts(bus))
				stripNodes[bus.id] = add(NodeKind::StripModules, bus.id);
			bool faded = false;
			for (const RenderSlot& slot : bus.slots) // the pre-fader ones come first
			{
				if (!slot.preFader && !std::exchange(faded, true))
					stripNodes.emplace(bus.id, add(NodeKind::BusFader, bus.id));
				slotNodes[slot.id] = add(NodeKind::PluginSlot, slot.id);
			}
			graph.audio.push_back({previous, static_cast<int>(i)});
		}
		const auto stripNode = [&stripNodes](ObjectId object, int own)
		{
			const auto found = stripNodes.find(object);
			return found != stripNodes.end() ? found->second : own;
		};
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
		{
			const RenderBus& bus = snapshot.busses[i];
			if (bus.parent < 0)
				continue;
			const int child = static_cast<int>(i);
			if (bus.direction == BusDirection::Output)
			{
				const int parent = busEntry[static_cast<size_t>(bus.parent)];
				graph.audio.push_back({child, parent});
				graph.channelMaps.push_back({child, parent, bus.parentChannels});
				continue;
			}
			std::vector<int> channels(
				static_cast<size_t>(channelCount(snapshot.busses[static_cast<size_t>(bus.parent)].format)), -1);
			for (size_t c = 0; c < bus.parentChannels.size(); ++c)
				channels[static_cast<size_t>(bus.parentChannels[c])] = static_cast<int>(c);
			const int first = busEntry[i];
			graph.audio.push_back({bus.parent, first});
			graph.channelMaps.push_back({bus.parent, first, std::move(channels)});
		}

		// A channel with plugin slots: its source node, then its pre-fader slot nodes, then the channel's node with
		// the strip and fader, then its post-fader slot nodes. What plays into the channel reaches its source node. A
		// slot whose stereo output is split (#638) feeds the two mono channels it is routed to instead of the nodes
		// after it in its own channel: its node runs in at least stereo, and the chain after it gets no audio from it.
		std::vector<int> entry(snapshot.channels.size());
		std::vector<int> outputNode(snapshot.channels.size()); // the channel's last node, -1 if a split ends it
		struct SplitOutput
		{
			int node = 0; // the slot's node
			int left = 0; // the destination channels, as indices into snapshot.channels
			int right = 0;
		};
		std::vector<SplitOutput> splits;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int channelNode = firstChannel + static_cast<int>(i);
			entry[i] = channelNode;
			outputNode[i] = channelNode;
			// An instrument whose further outputs play on returns has a source node too: their path branches off
			// after the instrument, before the latency of the channel's own strip. So has a channel whose strip has
			// side-chain sources: they meet the audio behind the source and its latency.
			const bool stripFed = !channel.stripSideChain.empty() || channel.stripFed ||
				std::any_of(fadingSends.begin(), fadingSends.end(),
					[&](const FadingSend& send)
					{
						return send.destination == static_cast<int>(i) && send.sideChain != 0 &&
							send.sideChainInput >= g_stripSideChainInput;
					});
			if (!stripFed && channel.slots.empty() &&
				(!channel.instrumentSlot || channel.instrumentSlot->outputs.empty()) && sources.count(channel.id) == 0)
				continue;
			const auto addSlot = [&](const RenderSlot& slot, int& previous, bool& splitBefore, bool postFader)
			{
				const ChannelFormat base = postFader ? channelOutputFormat(channel) : channel.format;
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::PluginSlot, slot.id, slotNodeFormat(base, slot), nullptr});
				if (!splitOutput(slot)) // what a split plays into other channels isn't the channel's output
					graph.nodes.back().chainOf = channel.id;
				slotNodes[slot.id] = node;
				if (!splitBefore)
					graph.audio.push_back({previous, node});
				splitBefore = splitOutput(slot);
				previous = node;
				if (splitBefore)
					splits.push_back({node, slot.splitLeft, slot.splitRight});
			};
			int previous = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::ChannelSource, channel.id, channel.format, nullptr});
			graph.nodes.back().chainOf = channel.id;
			entry[i] = previous;
			if (stripBeforeInserts(channel))
			{
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::StripModules, channel.id, channel.format, nullptr});
				graph.nodes.back().chainOf = channel.id;
				graph.audio.push_back({previous, node});
				stripNodes[channel.id] = previous = node;
			}
			bool splitBefore = false; // the slot before this one split its output: this one gets no audio from it
			for (const RenderSlot& slot : channel.slots)
				if (slot.preFader)
					addSlot(slot, previous, splitBefore, false);
			if (!splitBefore)
				graph.audio.push_back({previous, channelNode});
			int postPrevious = channelNode;
			bool postSplitBefore = false;
			bool post = false;
			for (const RenderSlot& slot : channel.slots)
				if (!slot.preFader)
				{
					addSlot(slot, postPrevious, postSplitBefore, true);
					post = true;
				}
			if (post)
				outputNode[i] = postSplitBefore ? -1 : postPrevious;
		}
		// A return that plays a further output of an instrument reads it from the instrument's processor, which it
		// follows by an event connection, as a pre-fader send follows its channel.
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
			if (const int instrument = snapshot.channels[i].outputOf;
				instrument >= 0 && snapshot.channels[static_cast<size_t>(instrument)].instrumentSlot)
				graph.events.push_back({entry[static_cast<size_t>(instrument)], entry[i]});
		// Routes a node's audio to a side-chain input of a plugin on a channel (#74): one in a slot, or the instrument
		// the channel's first node runs. One that doesn't run, as on a frozen track, takes none. Or to one of the
		// channel's strip (#3370).
		const auto toSideChain = [&](int from, ObjectId plugin, int channel, uint32_t input)
		{
			if (input >= g_stripSideChainInput)
			{
				graph.audio.push_back(
					{from, stripNode(plugin, firstChannel + channel), static_cast<int>(input - g_stripSideChainInput)});
				return;
			}
			const int port = static_cast<int>(input);
			const auto slot = slotNodes.find(plugin);
			if (slot != slotNodes.end())
				graph.audio.push_back({from, slot->second, port});
			else if (const RenderChannel& hosting = snapshot.channels[static_cast<size_t>(channel)];
				hosting.id == plugin && hosting.instrumentSlot)
				graph.audio.push_back({from, entry[static_cast<size_t>(channel)], port});
		};
		// A split slot's output: each side to its mono destination's first node, mapped channel to channel, so that
		// the destination's own inserts, fader and routing take that side. Both sides may go to the same channel.
		for (const SplitOutput& split : splits)
		{
			const int channels = channelCount(graph.nodes[static_cast<size_t>(split.node)].format);
			std::vector<int> left(static_cast<size_t>(channels), -1);
			std::vector<int> right(static_cast<size_t>(channels), -1);
			if (channels > 0)
				left[0] = 0;
			if (channels > 1)
				right[1] = 0;
			const int from = split.node;
			const int toLeft = entry[static_cast<size_t>(split.left)];
			const int toRight = entry[static_cast<size_t>(split.right)];
			if (split.left == split.right)
			{
				for (int c = 0; c < channels && c < 2; ++c)
					left[static_cast<size_t>(c)] = 0;
				graph.audio.push_back({from, toLeft});
				graph.channelMaps.push_back({from, toLeft, std::move(left)});
				continue;
			}
			graph.audio.push_back({from, toLeft});
			graph.channelMaps.push_back({from, toLeft, std::move(left)});
			graph.audio.push_back({from, toRight});
			graph.channelMaps.push_back({from, toRight, std::move(right)});
		}
		// Group/effect children enter before the parent's inserts, strip and fader. A mixdown of the child alone
		// can omit its downstream parent, in which case there is no connection to make.
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
			if (const RenderBus& bus = snapshot.busses[i]; bus.parentChannel != 0)
			{
				const auto parent = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[&bus](const RenderChannel& channel) { return channel.id == bus.parentChannel; });
				if (parent == snapshot.channels.end())
					continue;
				const int child = static_cast<int>(i);
				const int target = entry[static_cast<size_t>(parent - snapshot.channels.begin())];
				graph.audio.push_back({child, target});
				graph.channelMaps.push_back({child, target, bus.parentChannels});
			}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int node = outputNode[i];
			if (channel.input >= 0)
			{
				graph.audio.push_back({channel.input, entry[i], -1, true});
				if (channel.busChannel >= 0)
				{
					// A mono track that takes one channel of the bus (reference manual p. 472) hears that one only.
					std::vector<int> single(
						static_cast<size_t>(channelCount(snapshot.busses[static_cast<size_t>(channel.input)].format)),
						-1);
					single.at(static_cast<size_t>(channel.busChannel)) = 0;
					graph.channelMaps.push_back({channel.input, entry[i], std::move(single)});
				}
			}
			// The player and the internal feed or a modulator's side-chain input must reach the strip at the same
			// time. Keep the clips on a separate input so the strip can still apply the monitor gain to the internal
			// feed alone.
			if (needsClipPlayer(channel))
			{
				const int player = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::ClipPlayer, channel.id, channel.format, nullptr});
				graph.audio.push_back({player, entry[i], 0});
			}
			// An audio track records what the channel or the output bus it plays from plays, after that one's fader
			// (reference manual pp. 472-473): its node reaches the track's first node, and is processed before it.
			switch (channel.inputMix.kind)
			{
			case RenderTarget::Kind::None:
				break;
			case RenderTarget::Kind::Bus:
				graph.audio.push_back({channel.inputMix.index, entry[i]});
				break;
			case RenderTarget::Kind::Channel:
				if (outputNode[static_cast<size_t>(channel.inputMix.index)] >= 0)
					graph.audio.push_back({outputNode[static_cast<size_t>(channel.inputMix.index)], entry[i]});
				break;
			case RenderTarget::Kind::SideChain: // only an output's or a send's
				break;
			}
			if (channel.type == TrackType::Midi)
			{
				switch (channel.output.kind)
				{
				case RenderTarget::Kind::None:
					break;
				case RenderTarget::Kind::Bus:
					if (node >= 0)
						graph.audio.push_back({node, busEntry[static_cast<size_t>(channel.output.index)]});
					break;
				case RenderTarget::Kind::Channel:
					if (node >= 0)
						graph.events.push_back(
							{node, entry[static_cast<size_t>(channel.output.index)], -1, false, true});
					break;
				case RenderTarget::Kind::SideChain: // only an audio channel's
					break;
				}
			}
			else if (!switchesDirectRoutes(channel)) // otherwise through gates, added with the sends
			{
				// The channel's outputs, direct routes included, leave after the post-fader slots, as the main output.
				const std::vector<RenderTarget> active =
					channel.outputs.empty() && channel.output.kind != RenderTarget::Kind::None
					? std::vector<RenderTarget>{channel.output}
					: channel.outputs;
				for (const RenderTarget& target : active)
				{
					switch (target.kind)
					{
					case RenderTarget::Kind::None:
						break;
					case RenderTarget::Kind::Bus:
						if (node >= 0)
							graph.audio.push_back({node, busEntry[static_cast<size_t>(target.index)]});
						break;
					case RenderTarget::Kind::Channel:
						if (node >= 0)
							graph.audio.push_back({node, entry[static_cast<size_t>(target.index)]});
						break;
					case RenderTarget::Kind::SideChain:
						if (node >= 0)
							toSideChain(node, target.plugin, target.index, target.sideChainInput);
						break;
					}
				}
			}
		}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int from = firstChannel + static_cast<int>(i); // the channel node, after the pre-fader slots
			const int out = outputNode[i];                       // after the post-fader slots too
			const ChannelFormat output = channel.panned;
			const auto addSend = [&](int destination, int bus, uint32_t identity, ObjectId sideChain,
									 uint32_t sideChainInput, Panner panner)
			{
				const int node = static_cast<int>(graph.nodes.size());
				const ChannelFormat target = bus >= 0 ? snapshot.busses[static_cast<size_t>(bus)].format
													  : snapshot.channels[static_cast<size_t>(destination)].format;
				const ChannelFormat format = panner == Panner::Mono ? ChannelFormat::Stereo : channel.format;
				const ChannelFormat sendOutput = panner == Panner::Surround ? target : ChannelFormat::None;
				graph.nodes.push_back({NodeKind::Send, channel.id, format, nullptr, sendOutput, identity});
				graph.events.push_back({from, node});
				if (sideChain != 0)
					toSideChain(node, sideChain, destination, sideChainInput);
				else
					graph.audio.push_back({node,
						bus >= 0 ? busEntry[static_cast<size_t>(bus)] : entry[static_cast<size_t>(destination)]});
			};
			if (switchesDirectRoutes(channel) && out >= 0)
				for (const RenderDirectRoute& route : channel.directRoutes)
				{
					const int node = static_cast<int>(graph.nodes.size());
					graph.nodes.push_back(
						{NodeKind::DirectRoute, channel.id, output == ChannelFormat::None ? channel.format : output,
							nullptr, ChannelFormat::None, static_cast<uint32_t>(route.slot)});
					graph.audio.push_back({out, node});
					if (route.target.kind == RenderTarget::Kind::SideChain)
						toSideChain(node, route.target.plugin, route.target.index, route.target.sideChainInput);
					else
						graph.audio.push_back({node,
							route.target.kind == RenderTarget::Kind::Bus
								? busEntry[static_cast<size_t>(route.target.index)]
								: entry[static_cast<size_t>(route.target.index)]});
				}
			for (const RenderSend& send : channel.sends)
				addSend(send.destination, send.bus, static_cast<uint32_t>(send.number), send.sideChain,
					send.sideChainInput, send.panner);
			for (const FadingSend& send : fadingSends)
				if (send.channel == static_cast<int>(i))
					addSend(send.destination, send.bus,
						static_cast<uint32_t>(g_maxSends) + (send.number * 2) + send.slot, send.sideChain,
						send.sideChainInput, send.panner);
			for (const RenderCueSend& cue : channel.cueSends)
			{
				if (cue.destination < 0 || cue.destination >= static_cast<int>(snapshot.busses.size()))
					continue;
				const ChannelFormat format = cue.panner == Panner::Mono ? ChannelFormat::Stereo : channel.format;
				// A cue send with the surround panner or the format converter puts out its cue mix's format.
				const ChannelFormat cueOutput = cue.panner == Panner::Surround || cue.panner == Panner::Converter
					? snapshot.busses[static_cast<size_t>(cue.destination)].format
					: ChannelFormat::None;
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back(
					{NodeKind::CueSend, channel.id, format, nullptr, cueOutput, static_cast<uint32_t>(cue.slot)});
				graph.events.push_back({from, node});
				graph.audio.push_back({node, cue.destination});
			}
			// A side-chain source is a send from its channel into a slot's side-chain input (#74), whichever channel
			// the slot is on. It comes after the channel's other sends and follows them by an event connection when
			// it is pre-fader, as those do. Its identity continues past the sends' numbers, so it doesn't collide
			// with them.
			uint32_t sideChainIdentity = static_cast<uint32_t>(g_maxSends) * 3;
			const auto addSideChain = [&](const std::vector<RenderSideChainSource>& sources, int target)
			{
				for (const RenderSideChainSource& source : sources)
				{
					if (source.channel != static_cast<int>(i))
						continue;
					const int node = static_cast<int>(graph.nodes.size());
					graph.nodes.push_back({NodeKind::Send, channel.id,
						source.preFader || output == ChannelFormat::None ? channel.format : output, nullptr,
						ChannelFormat::None, sideChainIdentity++});
					if (source.preFader)
						graph.events.push_back({from, node});
					else if (out >= 0)
						graph.audio.push_back({out, node});
					graph.audio.push_back({node, target, static_cast<int>(source.input)});
				}
			};
			for (size_t d = 0; d < snapshot.channels.size(); ++d)
			{
				const RenderChannel& destination = snapshot.channels[d];
				for (const RenderSlot& slot : destination.slots)
				{
					const auto target = slotNodes.find(slot.id);
					if (target == slotNodes.end())
						continue;
					addSideChain(slot.sideChain, target->second);
				}
				if (destination.instrumentSlot)
					addSideChain(destination.instrumentSlot->sideChain, entry[d]);
				// A modulator's side-chain sources (#187, pp. 1075-1076): sends into the channel's own first node, at
				// the ports of the modulators' places, past the instrument's 0.
				for (const RenderModulator& modulator : destination.modulators)
					addSideChain(modulator.sideChain, entry[d]);
				// The strip's own side-chain sources go to the node that plays its modules (#3370), which is the
				// channel's own node unless pre-fader slots put them before it.
				addSideChain(destination.stripSideChain, stripNode(destination.id, firstChannel + static_cast<int>(d)));
				// The head-locked signal (#190, pp. 861, 865): the source's post-fader audio into the decoder's
				// side-chain input, past the instrument's and the modulators' ports, which the decoder adds to its
				// output unturned. It goes to the channel's own node, where the fader decodes, not to the strip's
				// node or the source node that come before the slots: only the fader node's output is the decoder's
				// format, also when the strip's modules move behind the fader.
				if (destination.decoderSideChain == static_cast<int>(i) && out >= 0)
				{
					const int node = static_cast<int>(graph.nodes.size());
					graph.nodes.push_back(
						{NodeKind::Send, channel.id, output == ChannelFormat::None ? channel.format : output, nullptr,
							ChannelFormat::None, sideChainIdentity++});
					graph.audio.push_back({out, node});
					graph.audio.push_back(
						{node, firstChannel + static_cast<int>(d), static_cast<int>(g_decoderSideChainInput)});
				}
			}
			for (size_t d = 0; d < snapshot.busses.size(); ++d)
			{
				const RenderBus& destination = snapshot.busses[d];
				for (const RenderSlot& slot : destination.slots)
					addSideChain(slot.sideChain, slotNodes.at(slot.id));
				addSideChain(destination.stripSideChain, stripNode(destination.id, static_cast<int>(d)));
			}
		}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
			for (size_t slot = 0; slot < snapshot.channels[i].midiSendOutputs.size(); ++slot)
			{
				const int output = snapshot.channels[i].midiSendOutputs[slot];
				if (output == -1)
					continue;
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::MidiSend, snapshot.channels[i].id, ChannelFormat::None, nullptr});
				graph.nodes.back().identity = static_cast<uint32_t>(slot);
				graph.events.push_back({entry[i], node});
				if (output >= 0)
					graph.events.push_back({node, entry[static_cast<size_t>(output)], -1, false, true});
			}

		// A drum sound's way to another instrument track (RenderChannel::soundOutputs): one node per channel and
		// instrument its sounds play on, after the channel's first node and to the instrument's. An output that names
		// no instrument track of the project gets no node: its events stay taken out and play nothing.
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			std::vector<ObjectId> targets;
			for (const std::string& output : channel.soundOutputs)
			{
				const ObjectId target = instrumentSoundOutput(output);
				if (target == 0 || std::find(targets.begin(), targets.end(), target) != targets.end())
					continue;
				const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[target](const RenderChannel& candidate)
					{ return candidate.id == target && candidate.type == TrackType::Instrument; });
				if (found == snapshot.channels.end())
					continue;
				targets.push_back(target);
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::SoundOutput, channel.id, ChannelFormat::None, nullptr});
				graph.events.push_back({entry[i], node});
				graph.events.push_back({node, entry[static_cast<size_t>(found - snapshot.channels.begin())]});
			}
		}

		// A layered instrument's source comes before its layers, which play its input (RenderChannel::layerOf).
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
			if (const int source = snapshot.channels[i].layerOf; source >= 0)
			{
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::LayerInput, snapshot.channels[i].id, ChannelFormat::None, nullptr});
				graph.events.push_back({entry[static_cast<size_t>(source)], node});
				graph.events.push_back({node, entry[i]});
			}

		const auto mainMix = std::find_if(
			snapshot.busses.begin(), snapshot.busses.end(), [](const RenderBus& bus) { return bus.mainMix; });
		for (const RenderVca& vca : snapshot.vcas)
		{
			if (vca.channels.empty())
				continue;
			const int node = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::VcaMeter, vca.id,
				mainMix != snapshot.busses.end() ? mainMix->format : ChannelFormat::Stereo, nullptr});
			for (const int channel : vca.channels)
				if (outputNode[static_cast<size_t>(channel)] >= 0)
					graph.audio.push_back({outputNode[static_cast<size_t>(channel)], node});
		}
		const auto listens = [&fading](const RenderChannel& channel)
		{
			return channel.format != ChannelFormat::None &&
				(channel.listen || std::find(fading.begin(), fading.end(), channel.id) != fading.end());
		};
		if (mainMix != snapshot.busses.end() &&
			std::any_of(snapshot.channels.begin(), snapshot.channels.end(), listens))
		{
			std::vector<int> nodes;
			for (size_t i = 0; i < snapshot.channels.size(); ++i)
			{
				const RenderChannel& channel = snapshot.channels[i];
				// AFL: the channel's output, after its fader, pan and post-fader slots. PFL: its pre-fader tap, which
				// the channel's node writes for the nodes that follow it by an event connection, as a pre-fader send.
				const bool post = !listenPreFader;
				if (!listens(channel) || (post && outputNode[i] < 0))
					continue;
				const ChannelFormat output =
					post && channel.panned != ChannelFormat::None ? channel.panned : channel.format;
				nodes.push_back(static_cast<int>(graph.nodes.size()));
				graph.nodes.push_back({NodeKind::Listen, channel.id, output, nullptr});
				if (post)
					graph.audio.push_back({outputNode[i], nodes.back()});
				else
					graph.events.push_back({firstChannel + static_cast<int>(i), nodes.back()});
			}
			const int listen = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::ListenBus, 0, mainMix->format, nullptr});
			for (const int node : nodes)
				graph.audio.push_back({node, listen});
		}
		return graph;
	}

	const char* toString(PrefetchLevel level)
	{
		switch (level)
		{
		case PrefetchLevel::Low:
			return "low";
		case PrefetchLevel::Normal:
			return "normal";
		case PrefetchLevel::High:
			return "high";
		case PrefetchLevel::Extra:
			return "extra";
		}
		return "low";
	}

	PrefetchDesc prefetchFor(PrefetchLevel level, double sampleRate)
	{
		constexpr std::array<uint32_t, 4> blocks = {2, 4, 8, 16};
		const auto block = static_cast<uint32_t>(std::max(1.0, std::round(512.0 * sampleRate / 48000.0)));
		return {block, blocks[std::min<size_t>(static_cast<size_t>(level), blocks.size() - 1)]};
	}

	std::vector<int> processingOrder(const GraphDesc& graph)
	{
		const int size = static_cast<int>(graph.nodes.size());
		std::vector<std::vector<int>> receivers(graph.nodes.size());
		std::vector<int> pending(graph.nodes.size(), 0); // connections from nodes not yet in the order
		for (const std::vector<Connection>* connections : {&graph.audio, &graph.events})
			for (const Connection& connection : *connections)
			{
				for (const int node : {connection.from, connection.to})
					if (node < 0 || node >= size)
						throw std::invalid_argument("a connection refers to no node " + std::to_string(node));
				receivers[static_cast<size_t>(connection.from)].push_back(connection.to);
				++pending[static_cast<size_t>(connection.to)];
			}

		// Kahn's algorithm, always taking the lowest ready index.
		std::priority_queue<int, std::vector<int>, std::greater<>> ready;
		for (int node = 0; node < size; ++node)
			if (pending[static_cast<size_t>(node)] == 0)
				ready.push(node);
		std::vector<int> order;
		order.reserve(graph.nodes.size());
		while (!ready.empty())
		{
			const int node = ready.top();
			ready.pop();
			order.push_back(node);
			for (const int receiver : receivers[static_cast<size_t>(node)])
				if (--pending[static_cast<size_t>(receiver)] == 0)
					ready.push(receiver);
		}
		if (order.size() != graph.nodes.size())
			throw std::invalid_argument("the processing graph has a cycle");
		return order;
	}

	namespace
	{
		// A worker that finds no ready node for this long leaves the cycle, so it doesn't spin at real-time priority
		// while the last nodes of a narrow part of the graph run. The audio thread stays until every node is done.
		constexpr auto g_idleSpin = std::chrono::microseconds(50);

		// A path's latency with a processor's own: added in 64 bits and no more than g_maxPathLatency, so that many
		// large latencies in a row never wrap around to a small one, which the delay lines would then be sized by.
		uint32_t addLatency(uint32_t path, uint32_t own)
		{
			return static_cast<uint32_t>(std::min<uint64_t>(uint64_t{path} + own, g_maxPathLatency));
		}

		// How long what ran ahead fades out where playback stops or goes elsewhere, in seconds.
		constexpr double g_restartFade = 0.005;

		// Where playback goes on after the block, for PrefetchChain::position.
		int64_t positionAfter(const TransportBlock& transport) noexcept
		{
			if (!transport.playing || transport.segmentCount == 0)
				return -1;
			const TransportSegment& last = transport.segments[transport.segmentCount - 1];
			return last.position + last.frames;
		}
	}

	// One parallel cycle: which nodes are ready, how many senders each still waits for, and what nodes cost.
	class CompiledGraph::Scheduler final : public rt::ParallelJob
	{
	public:
		explicit Scheduler(const CompiledGraph& graph)
			: m_graph(graph), m_waiting(std::make_unique<std::atomic<int>[]>(graph.m_nodes.size())),
			  m_ready(graph.m_nodes.size()), m_cost(graph.m_nodes.size(), 0), m_rank(graph.m_nodes.size(), 0)
		{
			for (size_t i = 0; i < graph.m_nodes.size(); ++i)
				if (graph.m_nodes[i].live && graph.m_nodes[i].senders == 0)
					m_roots.push_back(static_cast<int>(i));
		}

		void run(uint32_t frames, const TransportBlock& transport, rt::WorkerPool& workers, size_t helpers) noexcept
		{
			const std::vector<Node>& nodes = m_graph.m_nodes;
			m_frames = frames;
			m_transport = &transport;
			m_done.store(0, std::memory_order_relaxed);
			for (std::atomic<uint64_t>& busy : m_busy)
				busy.store(0, std::memory_order_relaxed);
			for (size_t i = 0; i < nodes.size(); ++i)
				m_waiting[i].store(nodes[i].senders, std::memory_order_relaxed);

			// The longest path of measured work from a node to the end goes first.
			for (auto index = m_graph.m_order.rbegin(); index != m_graph.m_order.rend(); ++index)
			{
				const auto i = static_cast<size_t>(*index);
				uint64_t after = 0;
				for (const int receiver : nodes[i].receivers)
					after = std::max(after, m_rank[static_cast<size_t>(receiver)]);
				m_rank[i] = m_cost[i] + after;
			}
			std::sort(m_roots.begin(), m_roots.end(),
				[this](int a, int b)
				{
					const uint64_t rankA = m_rank[static_cast<size_t>(a)];
					const uint64_t rankB = m_rank[static_cast<size_t>(b)];
					return rankA != rankB ? rankA > rankB : a < b;
				});
			for (const int root : m_roots)
				m_ready.tryPush(root); // never full: it holds every node
			workers.run(*this, helpers);
		}

		// The serial path's time, all on thread 0.
		void processedAlone(uint64_t nanoseconds) noexcept
		{
			for (std::atomic<uint64_t>& busy : m_busy)
				busy.store(0, std::memory_order_relaxed);
			m_busy[0].store(nanoseconds, std::memory_order_relaxed);
		}

		uint64_t busy(size_t thread) const
		{
			return thread < m_busy.size() ? m_busy[thread].load(std::memory_order_relaxed) : 0;
		}

		void work(size_t thread) noexcept override
		{
			// The time on nodes adds up here and reaches m_busy once, when the thread leaves: the counters share
			// cache lines, which every node's update would pass between the threads.
			uint64_t busy = 0;
			workOn(thread, busy);
			if (thread < m_busy.size())
				m_busy[thread].fetch_add(busy, std::memory_order_relaxed);
		}

	private:
		void workOn(size_t thread, uint64_t& busy) noexcept
		{
			const std::vector<Node>& nodes = m_graph.m_nodes;
			auto idleSince = std::chrono::steady_clock::time_point::max();
			while (m_done.load(std::memory_order_acquire) < m_graph.m_liveCount)
			{
				int index = 0;
				if (!m_ready.tryPop(index))
				{
					if (thread != 0)
					{
						const auto now = std::chrono::steady_clock::now();
						if (idleSince == std::chrono::steady_clock::time_point::max())
							idleSince = now;
						else if (now - idleSince > g_idleSpin)
							return;
					}
					rt::cpuPause();
					continue;
				}
				idleSince = std::chrono::steady_clock::time_point::max();
				const auto i = static_cast<size_t>(index);
				const auto start = std::chrono::steady_clock::now();
				m_graph.processNode(i, m_frames, *m_transport);
				const auto nanoseconds = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
						.count());
				m_cost[i] = m_cost[i] - (m_cost[i] / 8) + (nanoseconds / 8); // a moving average over a few blocks
				busy += nanoseconds;

				// The last sender to finish makes a receiver ready; its acquire sees every sender's output.
				for (const int receiver : nodes[i].receivers)
					if (m_waiting[static_cast<size_t>(receiver)].fetch_sub(1, std::memory_order_acq_rel) == 1)
						m_ready.tryPush(receiver);
				m_done.fetch_add(1, std::memory_order_acq_rel);
			}
		}

		const CompiledGraph& m_graph;
		std::unique_ptr<std::atomic<int>[]> m_waiting; // per node, the senders not done yet
		rt::MpmcQueue<int> m_ready;
		std::atomic<size_t> m_done{0};
		uint32_t m_frames = 0;
		const TransportBlock* m_transport = nullptr;
		// Written by the thread that processes the node and read at the start of the next cycle, after run returned.
		std::vector<uint64_t> m_cost; // nanoseconds per node
		std::vector<uint64_t> m_rank; // a node's cost plus the most its receivers have ahead of them
		std::vector<int> m_roots;     // the nodes that receive from none
		std::array<std::atomic<uint64_t>, g_maxThreads> m_busy{}; // per thread, nanoseconds in this block
	};

	// A routed MIDI connection's events waiting for the instrument's late audio. The destination's processing
	// thread owns what is queued and what it let through. The notes stay across rebuilds, even when a delay begins.
	class CompiledGraph::EventDelay
	{
	public:
		EventDelay(bool delaysEvents, std::shared_ptr<RoutedMidiNotes> notes)
			: m_events(delaysEvents ? 8 * g_maxEventsPerBlock : 0),
			  m_sysex(delaysEvents ? std::make_unique<SysexRing>(2 * g_maxLinkedSysex, g_maxLinkedSysex) : nullptr),
			  m_notes(std::move(notes))
		{
		}

		bool hasQueue() const noexcept { return !m_events.empty(); }
		const std::shared_ptr<RoutedMidiNotes>& notes() const noexcept { return m_notes; }

		void addTo(const EventBuffer& input, EventBuffer& output, uint32_t frames, uint32_t delay) noexcept
		{
			output.nextSource();
			if (m_notes)
				m_notes->started.reset();
			if (!hasQueue())
			{
				for (const ProcessEvent& event : input)
					deliver(event, output);
				return;
			}
			if (frames != 0)
				m_sysex->release(m_playedSysex); // the previous block is done with its bytes
			const uint64_t end = m_frame + frames;
			while (m_size != 0 && at(0).frame < end)
			{
				const LinkEvent& next = at(0);
				play(next.event, next.frame, output);
				m_playedSysex = next.sysexEnd;
				m_read = (m_read + 1) % m_events.size();
				--m_size;
			}
			for (const ProcessEvent& event : input)
			{
				// If compensation shrank, keep the already queued events ahead of new ones from this source.
				const uint64_t due = std::max(m_lastFrame, m_frame + event.offset + delay);
				if (due < end || (frames == 0 && delay == 0 && m_size == 0))
					play(event, due, output);
				else if (!queue(event, due))
					continue;
				m_lastFrame = due;
			}
			m_frame = end;
		}

	private:
		LinkEvent& at(size_t offset) noexcept { return m_events[(m_read + offset) % m_events.size()]; }

		void play(ProcessEvent event, uint64_t due, EventBuffer& output) const noexcept
		{
			event.offset = due > m_frame ? static_cast<uint32_t>(due - m_frame) : 0;
			deliver(event, output);
		}

		void deliver(const ProcessEvent& event, EventBuffer& output) const noexcept
		{
			const bool added = endsNotes(event) ? output.addEnd(event) : output.add(event);
			using Type = ProcessEvent::Type;
			if (added && m_notes && (event.type == Type::NoteOn || event.type == Type::NoteOff))
			{
				const auto note = static_cast<size_t>(noteKey(event));
				const bool on = event.type == Type::NoteOn;
				m_notes->held[note] = on;
				m_notes->started[note] = on;
			}
		}

		bool queue(ProcessEvent event, uint64_t due) noexcept
		{
			if (m_size == m_events.size())
			{
				if (!endsNotes(event))
					return false;
				// Like EventBuffer, make room for a note-off or pedal-up by dropping a non-ending event.
				size_t replace = m_size;
				while (replace > 0 && endsNotes(at(replace - 1).event))
					--replace;
				if (replace == 0)
					return false;
				for (size_t i = replace; i < m_size; ++i)
					at(i - 1) = at(i);
				--m_size;
			}
			if (event.type == ProcessEvent::Type::SysEx)
			{
				event.data = m_sysex->write(event.data, event.size);
				if (event.data == nullptr)
					return false;
			}
			at(m_size++) = {due, event, m_sysex->written()};
			return true;
		}

		std::vector<LinkEvent> m_events;
		std::unique_ptr<SysexRing> m_sysex;
		std::shared_ptr<RoutedMidiNotes> m_notes; // direct MIDI routes; the MIDI send tap tracks its own notes
		uint64_t m_frame = 0;
		uint64_t m_lastFrame = 0;
		uint64_t m_playedSysex = 0;
		size_t m_read = 0;
		size_t m_size = 0;
	};

	CompiledGraph::CompiledGraph(
		const GraphDesc& graph, double sampleRate, uint32_t maxFrames, const CompiledGraph* previous)
		: m_sampleRate(sampleRate), m_maxFrames(maxFrames), m_order(processingOrder(graph))
	{
		rt::assertNotRealtime("compiling a processing graph");

		// A graph that prefetches prepares its processors, and sizes its buffers, for the longer of the device's block
		// and the prefetch block: the prefetched nodes process blocks of their own, however short the device's are.
		const bool prefetching = graph.prefetch.block > 0 && graph.prefetch.blocks > 0;
		const uint32_t bufferFrames = prefetching ? std::max(maxFrames, graph.prefetch.block) : maxFrames;
		size_t channels = 0;
		size_t sideChainBuses = 0;
		m_nodes.reserve(graph.nodes.size());
		for (const NodeDesc& desc : graph.nodes)
		{
			Node node;
			node.kind = desc.kind;
			node.object = desc.object;
			node.identity = desc.identity;
			node.chainOf = desc.chainOf;
			node.toDevice = desc.toDevice;
			node.deviceInput = desc.deviceInput;
			node.channels = channelCount(desc.format);
			node.outputChannels = desc.output == ChannelFormat::None ? node.channels : channelCount(desc.output);
			node.processor = desc.processor.get();
			node.firstChannel = channels;
			channels += static_cast<size_t>(std::max(node.channels, node.outputChannels));
			if (desc.processor)
			{
				desc.processor->prepareFor(sampleRate, bufferFrames);
				m_processors.push_back(desc.processor);
			}
			m_nodes.push_back(std::move(node));
		}
		// Anticipative processing: a node is prefetched when it isn't live itself and none of its senders is.
		std::vector<std::vector<int>> senderNodes(m_nodes.size());
		for (const std::vector<Connection>* connections : {&graph.audio, &graph.events})
			for (const Connection& connection : *connections)
				senderNodes[static_cast<size_t>(connection.to)].push_back(connection.from);
		for (size_t i = 0; i < m_nodes.size(); ++i)
			m_nodes[i].live = !prefetching || graph.nodes[i].live;
		for (const int index : m_order)
		{
			Node& node = m_nodes[static_cast<size_t>(index)];
			for (const int sender : senderNodes[static_cast<size_t>(index)])
				node.live = node.live || m_nodes[static_cast<size_t>(sender)].live;
		}
		// Side-chain connections first, by node and side-chain input, so that each input gets its bus in the order of
		// its sources' node indices.
		std::vector<std::map<int, std::vector<int>>> sideChainInputs(m_nodes.size());
		std::vector<std::vector<std::pair<int, bool>>> mainInputs(m_nodes.size());
		for (const Connection& connection : graph.audio)
		{
			if (connection.port < 0)
				mainInputs[static_cast<size_t>(connection.to)].emplace_back(connection.from, connection.liveInput);
			else
				sideChainInputs[static_cast<size_t>(connection.to)][connection.port].push_back(connection.from);
		}
		for (const Connection& connection : graph.events)
			m_nodes[static_cast<size_t>(connection.to)].eventInputs.push_back(connection.from);
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			Node& node = m_nodes[i];
			node.firstSideChain = sideChainBuses;
			std::sort(mainInputs[i].begin(), mainInputs[i].end());
			for (const auto& [from, liveInput] : mainInputs[i])
			{
				node.audioInputs.push_back(from);
				node.audioInputsLive.push_back(liveInput ? 1 : 0);
			}
			std::sort(node.eventInputs.begin(), node.eventInputs.end());
			int ports = 0;
			for (const auto& [port, froms] : sideChainInputs[i])
				ports = std::max(ports, port + 1);
			node.sideChains.resize(static_cast<size_t>(ports));
			for (auto& [port, froms] : sideChainInputs[i])
			{
				SideChainBus& bus = node.sideChains[static_cast<size_t>(port)];
				// The decoder's side-chain input carries the head-locked signal in the channel's output format (pp.
				// 861, 865), which the decoder adds to its decoded output; the others carry the node's own.
				const NodeDesc& own = graph.nodes[i];
				const ChannelFormat written = own.output == ChannelFormat::None ? own.format : own.output;
				bus.format = static_cast<uint32_t>(port) == g_decoderSideChainInput ? written : own.format;
				bus.channels = channelCount(bus.format);
				std::sort(froms.begin(), froms.end());
				for (const int from : froms)
				{
					SideChainSource source;
					source.from = from;
					bus.inputs.push_back(std::move(source));
				}
			}
			sideChainBuses += node.sideChains.size();
		}
		for (Node& node : m_nodes)
			for (SideChainBus& bus : node.sideChains)
			{
				bus.firstChannel = channels;
				channels += static_cast<size_t>(bus.channels);
			}
		compileChains(graph, channels);
		std::map<std::pair<int, int>, const std::vector<int>*> mapped;
		for (const ChannelMap& map : graph.channelMaps)
			mapped[{map.from, map.to}] = &map.channels;
		for (size_t i = 0; i < m_nodes.size(); ++i)
			for (const int input : m_nodes[i].audioInputs)
			{
				if (const auto map = mapped.find({input, static_cast<int>(i)}); map != mapped.end())
				{
					std::vector<Tap>& taps = m_nodes[i].taps.emplace_back();
					const std::vector<int>& targets = *map->second;
					for (size_t c = 0; c < targets.size(); ++c)
					{
						if (targets[c] < 0)
							continue;
						if (static_cast<int>(c) >= m_nodes[static_cast<size_t>(input)].outputChannels ||
							targets[c] >= m_nodes[i].channels)
							throw std::invalid_argument("a connection maps a channel that isn't there");
						taps.push_back({static_cast<int>(c), targets[c], 1.0f});
					}
					continue;
				}
				const NodeDesc& sender = graph.nodes[static_cast<size_t>(input)];
				const ChannelFormat from = sender.output == ChannelFormat::None ? sender.format : sender.output;
				const std::vector<float> gains = conversionGains(from, graph.nodes[i].format, graph.centerGain);
				const int sources = channelCount(from);
				std::vector<Tap>& taps = m_nodes[i].taps.emplace_back();
				for (size_t g = 0; g < gains.size(); ++g)
					if (gains[g] != 0.0f)
						taps.push_back({static_cast<int>(g) % sources, static_cast<int>(g) / sources, gains[g]});
			}
		// A side-chain bus carries its own format, so its sources convert into it as the main inputs do.
		for (Node& node : m_nodes)
			for (SideChainBus& bus : node.sideChains)
				for (SideChainSource& source : bus.inputs)
				{
					const NodeDesc& sender = graph.nodes[static_cast<size_t>(source.from)];
					const ChannelFormat from = sender.output == ChannelFormat::None ? sender.format : sender.output;
					const std::vector<float> gains = conversionGains(from, bus.format, graph.centerGain);
					const int sources = channelCount(from);
					for (size_t g = 0; g < gains.size() && sources > 0; ++g)
						if (gains[g] != 0.0f)
							source.taps.push_back(
								{static_cast<int>(g) % sources, static_cast<int>(g) / sources, gains[g]});
				}
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			Node& node = m_nodes[i];
			std::vector<int> senders = node.audioInputs;
			for (const SideChainBus& bus : node.sideChains)
				for (const SideChainSource& source : bus.inputs)
					senders.push_back(source.from);
			senders.insert(senders.end(), node.eventInputs.begin(), node.eventInputs.end());
			if (node.chainPrevious >= 0)
				senders.push_back(node.chainPrevious); // a chain's nodes run one after the other
			std::sort(senders.begin(), senders.end());
			senders.erase(std::unique(senders.begin(), senders.end()), senders.end());
			// A live node's prefetched senders are done before the cycle starts: their links hold what they sent.
			node.senders = static_cast<int>(std::count_if(senders.begin(), senders.end(),
				[this](int sender) { return m_nodes[static_cast<size_t>(sender)].live; }));
			for (const int sender : senders)
				m_nodes[static_cast<size_t>(sender)].receivers.push_back(static_cast<int>(i));
		}
		assignIdentities();

		// Every output bus that plays on the device is late by the longest of them, so the device's outputs stay
		// aligned with each other: the first pass finds each node's own path latency, the second raises those busses
		// to the longest one, and what follows them with it (#71). Child busses feed their parent and are not raised.
		// A bus's inputs are at least as late as its output is, less what its own nodes from there on delay: with
		// inserts the delay sits on what plays into its first node, where no change of the slots moves it (#2911).
		std::vector<uint32_t> toOutput(m_nodes.size(), 0); // the latency from a bus's node to the end of its output
		for (auto index = m_order.rbegin(); index != m_order.rend(); ++index)
		{
			const Node& node = m_nodes[static_cast<size_t>(*index)];
			if (!node.toDevice)
				continue;
			uint32_t after = 0;
			for (const int receiver : node.receivers)
				after = std::max(after, toOutput[static_cast<size_t>(receiver)]);
			toOutput[static_cast<size_t>(*index)] =
				addLatency(after, node.processor != nullptr ? node.processor->latency() : 0);
		}
		const auto inputFloor = [this, &toOutput](size_t index, uint32_t outputFloor)
		{ return m_nodes[index].toDevice && outputFloor > toOutput[index] ? outputFloor - toOutput[index] : 0; };
		const auto computeLatencies = [this, &inputFloor](uint32_t outputFloor)
		{
			for (const int index : m_order)
			{
				Node& node = m_nodes[static_cast<size_t>(index)];
				uint32_t latency = inputFloor(static_cast<size_t>(index), outputFloor);
				// Live input from an input bus arrives as late as the bus makes it, but doesn't delay the channel's
				// own material, so its path latency doesn't count here.
				for (size_t input = 0; input < node.audioInputs.size(); ++input)
					if (node.audioInputsLive[input] == 0)
						latency = std::max(latency, m_nodes[static_cast<size_t>(node.audioInputs[input])].pathLatency);
				// Events carry no audio, but a pre-fader send node gets its audio from its channel's tap and follows
				// that channel by an event connection, so both kinds of input count.
				for (const int input : node.eventInputs)
					latency = std::max(latency, m_nodes[static_cast<size_t>(input)].pathLatency);
				// A side-chain input is an audio input of the node too: it counts in the path latency like any other.
				for (const SideChainBus& bus : node.sideChains)
					for (const SideChainSource& source : bus.inputs)
						latency = std::max(latency, m_nodes[static_cast<size_t>(source.from)].pathLatency);
				node.inputLatency = latency;
				node.pathLatency = addLatency(latency, node.processor != nullptr ? node.processor->latency() : 0);
			}
		};
		computeLatencies(0);
		for (const Node& node : m_nodes)
			if (node.toDevice)
				m_outputLatency = std::max(m_outputLatency, node.pathLatency);
		if (m_outputLatency > 0)
			computeLatencies(m_outputLatency);
		compileEventDelays(graph, previous);

		// Delay every audio input that arrives earlier than the node's longest one, so all of them line up, the
		// side-chain inputs with the main ones. The rings are allocated here, once, so the audio thread never
		// allocates. What a previous graph holds for the same node and input is only matched here: which line it is,
		// and whether it is the one that played, is read at the swap on the audio thread (#2510). An input that needs
		// no delay anymore still gets a state if a previous graph had a line for it, to fade that line out.
		m_delayStorage = std::make_shared<DelayStorage>();
		size_t delaySamples = 0;
		size_t delaySlots = 0;
		size_t delayStates = 0;
		for (size_t index = 0; index < m_nodes.size(); ++index)
		{
			Node& node = m_nodes[index];
			uint32_t longest = inputFloor(index, m_outputLatency);
			for (size_t input = 0; input < node.audioInputs.size(); ++input)
				if (node.audioInputsLive[input] == 0)
					longest = std::max(longest, m_nodes[static_cast<size_t>(node.audioInputs[input])].pathLatency);
			for (const SideChainBus& bus : node.sideChains)
				for (const SideChainSource& source : bus.inputs)
					longest = std::max(longest, m_nodes[static_cast<size_t>(source.from)].pathLatency);
			const auto addDelay = [&](int fromIndex, bool liveInput, int sideChain, InputDelay& delay)
			{
				++delayStates;
				const Node& from = m_nodes[static_cast<size_t>(fromIndex)];
				const uint32_t fromLatency = liveInput ? 0 : from.pathLatency;
				std::shared_ptr<const DelayState> source;
				if (previous != nullptr)
					source = previous->findDelay(
						{m_identities[index], m_senders[static_cast<size_t>(fromIndex)], sideChain});
				if (fromLatency >= longest)
				{
					// The input arrives with the longest path: no line. One it had is faded out at the swap.
					if (source != nullptr)
					{
						auto state = std::make_shared<DelayState>();
						state->channels = std::max(0, from.outputChannels);
						state->previous = std::move(source);
						state->pending.store(true, std::memory_order_relaxed);
						delay.state = std::move(state);
						m_carryPending = true;
					}
					return;
				}
				const uint32_t frames = longest - fromLatency;
				const int channels = std::max(0, from.outputChannels);
				auto state = std::make_shared<DelayState>();
				state->storage = m_delayStorage;
				state->firstSample = delaySamples;
				state->positionSlot = delaySlots++;
				state->frames = frames;
				state->channels = channels;
				delaySamples += size_t{frames} * static_cast<size_t>(channels);
				// The line it held, or held before it changed length, is taken over at the swap. Without one it is
				// pending too, which tells a graph after this one whether this line ever played.
				state->previous = std::move(source);
				state->pending.store(true, std::memory_order_relaxed);
				m_carryPending = true;
				delay.state = std::move(state);
			};
			node.delays.resize(node.audioInputs.size());
			for (size_t input = 0; input < node.audioInputs.size(); ++input)
				addDelay(node.audioInputs[input], node.audioInputsLive[input] != 0, -1, node.delays[input]);
			for (size_t bus = 0; bus < node.sideChains.size(); ++bus)
				for (SideChainSource& source : node.sideChains[bus].inputs)
					addDelay(source.from, false, static_cast<int>(bus), source.delay);
		}
		m_delayStorage->samples.assign(delaySamples, 0.0f);
		m_delayStorage->positions.assign(delaySlots, 0u);
		m_resolvedPrevious.assign(delayStates, {});

		// The most live nodes at one depth: they are independent, so that many threads can work at once. Prefetched
		// nodes are not scheduled, so they neither take a place at a depth nor push their receivers deeper.
		std::vector<size_t> depth(m_nodes.size(), 0);
		std::vector<size_t> atDepth(m_nodes.size() + 1, 0);
		for (const int index : m_order)
		{
			const auto i = static_cast<size_t>(index);
			if (!m_nodes[i].live)
				continue;
			for (const int receiver : m_nodes[i].receivers)
				depth[static_cast<size_t>(receiver)] = std::max(depth[static_cast<size_t>(receiver)], depth[i] + 1);
			m_width = std::max(m_width, ++atDepth[depth[i]]);
		}

		m_samples.assign(channels * bufferFrames, 0.0f);
		m_channels.resize(channels);
		for (size_t c = 0; c < channels; ++c)
			m_channels[c] = m_samples.data() + (c * bufferFrames);
		m_sideChainBuses.assign(sideChainBuses, AudioBus{});
		for (const Node& node : m_nodes)
			for (size_t bus = 0; bus < node.sideChains.size(); ++bus)
			{
				AudioBus& audio = m_sideChainBuses[node.firstSideChain + bus];
				audio.channels = node.sideChains[bus].channels;
				audio.audio = audio.channels > 0 ? m_channels.data() + node.sideChains[bus].firstChannel : nullptr;
			}
		m_eventsIn.assign(m_nodes.size(), EventBuffer(g_maxEventsPerBlock));
		m_eventsOut.assign(m_nodes.size(), EventBuffer(g_maxEventsPerBlock));

		for (const int index : m_order)
			(m_nodes[static_cast<size_t>(index)].live ? m_liveOrder : m_prefetchedNodes).push_back(index);
		m_liveCount = m_liveOrder.size();
		if (prefetching && !m_prefetchedNodes.empty())
		{
			// A link for each prefetched node that a live node receives from, or that is linked: audio for what it
			// sends as audio, events for what it sends as events.
			// The lead covers at least a device block: with fewer blocks, process would find the links short of its
			// frames and play silence for the prefetched nodes in every block.
			m_prefetchBlock = graph.prefetch.block;
			m_prefetchBlocks = std::max(graph.prefetch.blocks, (maxFrames + m_prefetchBlock - 1) / m_prefetchBlock);
			const uint32_t capacity = m_prefetchBlock * (m_prefetchBlocks + 1);
			std::vector<char> audioLink(m_nodes.size(), 0);
			std::vector<char> eventLink(m_nodes.size(), 0);
			const auto prefetchedInput = [this](const Node& receiver, int input)
			{ return receiver.live && !m_nodes[static_cast<size_t>(input)].live; };
			for (size_t i = 0; i < m_nodes.size(); ++i)
			{
				if (!m_nodes[i].live && graph.nodes[i].linked)
					audioLink[i] = 1;
				for (const int input : m_nodes[i].audioInputs)
					if (prefetchedInput(m_nodes[i], input))
						audioLink[static_cast<size_t>(input)] = 1;
				for (const SideChainBus& bus : m_nodes[i].sideChains)
					for (const SideChainSource& source : bus.inputs)
						if (prefetchedInput(m_nodes[i], source.from))
							audioLink[static_cast<size_t>(source.from)] = 1;
				for (const int input : m_nodes[i].eventInputs)
					if (prefetchedInput(m_nodes[i], input))
						eventLink[static_cast<size_t>(input)] = 1;
			}
			for (size_t i = 0; i < m_nodes.size(); ++i)
			{
				if (audioLink[i] == 0 && eventLink[i] == 0)
					continue;
				auto link = std::make_unique<PrefetchLink>();
				link->node = static_cast<int>(i);
				link->channels = audioLink[i] != 0 ? m_nodes[i].outputChannels : 0;
				link->capacity = capacity;
				link->samples.assign(static_cast<size_t>(link->channels) * capacity, 0.0f);
				if (eventLink[i] != 0)
				{
					link->events.resize(g_maxEventsPerBlock * (m_prefetchBlocks + 1));
					// Room for the blocks the link holds and those that the device's last block came from.
					const uint32_t played = (maxFrames + m_prefetchBlock - 1) / m_prefetchBlock;
					link->sysex = std::make_unique<SysexRing>(
						g_maxLinkedSysex * (m_prefetchBlocks + 1 + played), g_maxLinkedSysex);
				}
				m_links.push_back(std::move(link));
			}
		}
		m_scheduler = std::make_unique<Scheduler>(*this);
	}

	CompiledGraph::~CompiledGraph() = default;

	void CompiledGraph::compileChains(const GraphDesc& graph, size_t& channels)
	{
		for (Node& node : m_nodes)
		{
			node.firstSent = node.firstChannel;
			node.ring = nullptr;
			node.chainPrevious = -1;
		}
		m_stream = graph.stream;
		const auto refuse = [](const char* why)
		{ throw std::invalid_argument(std::string("a chain can't be processed ahead: ") + why); };
		std::vector<int> rank(m_nodes.size(), 0);
		for (size_t position = 0; position < m_order.size(); ++position)
			rank[static_cast<size_t>(m_order[position])] = static_cast<int>(position);
		for (const PrefetchChainDesc& input : graph.chains)
		{
			if (graph.stream == nullptr || input.chain == nullptr || input.nodes.empty())
				refuse("it has no nodes or no stream");
			PrefetchChainDesc desc = input;
			for (const int node : desc.nodes)
				if (node < 0 || node >= static_cast<int>(m_nodes.size()))
					refuse("a node is missing");
			std::sort(desc.nodes.begin(), desc.nodes.end(),
				[&rank](int a, int b) { return rank[static_cast<size_t>(a)] < rank[static_cast<size_t>(b)]; });
			const int chainIndex = static_cast<int>(m_chains.size());
			for (size_t n = 0; n < desc.nodes.size(); ++n)
			{
				Node& node = m_nodes[static_cast<size_t>(desc.nodes[n])];
				if (node.chain >= 0)
					refuse("a node plays in two chains");
				node.chain = chainIndex;
				node.chainPrevious = n > 0 ? desc.nodes[n - 1] : -1;
			}
			if (desc.outputs.empty())
			{
				const int last = desc.nodes.back();
				const Node& node = m_nodes[static_cast<size_t>(last)];
				if (node.outputChannels != desc.chain->main.channels)
					refuse("it has other channels");
				desc.outputs.push_back({last, std::shared_ptr<PrefetchRing>(desc.chain, &desc.chain->main)});
			}
			Chain chain;
			chain.ringCapacity = UINT32_MAX;
			for (const PrefetchOutput& output : desc.outputs)
			{
				if (output.node < 0 || output.node >= static_cast<int>(m_nodes.size()) || output.ring == nullptr)
					refuse("an output is missing");
				Node& node = m_nodes[static_cast<size_t>(output.node)];
				if (node.chain != chainIndex)
					refuse("an output is not in the chain");
				if (node.ring != nullptr)
					refuse("a node has two output rings");
				if (node.outputChannels != output.ring->channels || output.ring->capacity == 0)
					refuse("it has other channels");
				node.ring = output.ring.get();
				node.firstSent = channels;
				channels += static_cast<size_t>(std::max(0, node.outputChannels));
				chain.outputs.push_back({output.node, output.ring.get()});
				chain.ringCapacity = std::min(chain.ringCapacity, output.ring->capacity);
			}
			chain.desc = std::move(desc);
			m_chains.push_back(std::move(chain));
		}
		// What runs ahead must read only its own nodes and the rings of chains that run ahead too, and take no events
		// from or leave none for nodes outside it.
		const auto chainOf = [this](int node)
		{
			return node >= 0 && node < static_cast<int>(m_nodes.size()) ? m_nodes[static_cast<size_t>(node)].chain : -1;
		};
		for (const Chain& chain : m_chains)
		{
			if (!chain.desc.ahead)
				continue;
			for (const int index : chain.desc.nodes)
			{
				const Node& node = m_nodes[static_cast<size_t>(index)];
				if (!node.sideChains.empty())
					refuse("a side-chain input plays into it");
				for (size_t input = 0; input < node.audioInputs.size(); ++input)
				{
					const int from = node.audioInputs[input];
					const int fromChain = chainOf(from);
					if (fromChain == node.chain || node.audioInputsLive[input] != 0)
						continue;
					if (fromChain < 0)
						refuse("live input plays into it");
					if (!m_chains[static_cast<size_t>(fromChain)].desc.ahead)
						refuse("its input runs in the device's block");
					if (m_nodes[static_cast<size_t>(from)].ring == nullptr)
						refuse("an input has no ring");
				}
			}
		}
		for (const Connection& connection : graph.events)
		{
			const int fromChain = chainOf(connection.from);
			const int toChain = chainOf(connection.to);
			if (fromChain == toChain)
				continue;
			if (fromChain >= 0 && m_chains[static_cast<size_t>(fromChain)].desc.ahead)
				refuse("events leave it");
			if (toChain >= 0 && m_chains[static_cast<size_t>(toChain)].desc.ahead)
				refuse("events come into it");
		}
		for (size_t c = 0; c < m_chains.size(); ++c)
		{
			Chain& chain = m_chains[c];
			std::set<int> upstream;
			int scratchChannels = 0;
			for (const int index : chain.desc.nodes)
			{
				const Node& node = m_nodes[static_cast<size_t>(index)];
				for (const int from : node.audioInputs)
				{
					const int fromChain = chainOf(from);
					if (fromChain >= 0 && fromChain != static_cast<int>(c))
					{
						upstream.insert(fromChain);
						scratchChannels = std::max(scratchChannels, m_nodes[static_cast<size_t>(from)].outputChannels);
					}
				}
			}
			chain.upstream.assign(upstream.begin(), upstream.end());
			chain.scratchChannels = scratchChannels;
			if (scratchChannels > 0)
				chain.scratch.assign(static_cast<size_t>(scratchChannels) * m_maxFrames, 0.0f);
		}
	}

	std::shared_ptr<const RoutedMidiNotes> CompiledGraph::routedMidiNotes(ObjectId from, ObjectId to) const
	{
		const auto route = m_eventDelayStates.find({{NodeKind::Channel, from, 0}, {NodeKind::Channel, to, 0}});
		return route != m_eventDelayStates.end() ? route->second->notes() : nullptr;
	}

	void CompiledGraph::compileEventDelays(const GraphDesc& graph, const CompiledGraph* previous)
	{
		for (const Connection& connection : graph.events)
		{
			if (!connection.compensateEvents)
				continue;
			const auto from = static_cast<size_t>(connection.from);
			const auto to = static_cast<size_t>(connection.to);
			const Node& sender = m_nodes[from];
			Node& target = m_nodes[to];
			const bool direct = sender.kind != NodeKind::MidiSend;
			// A MIDI send gets the events of its source's sequencer. An instrument's sequencer already plays
			// behind the transport by its input latency, before the instrument and strip add their own latency.
			const Node& sequencer = direct ? sender : m_nodes[static_cast<size_t>(sender.eventInputs.front())];
			const uint32_t delay = target.inputLatency - sequencer.inputLatency;
			const auto key = std::make_pair(m_senders[from], m_senders[to]);
			std::shared_ptr<EventDelay> state;
			if (previous != nullptr)
				if (const auto old = previous->m_eventDelayStates.find(key); old != previous->m_eventDelayStates.end())
					state = old->second;
			if (!state && delay == 0 && !direct)
				continue;
			if (!state || (delay != 0 && !state->hasQueue()))
			{
				// Keep the notes already sounding if a route starts delaying while they play.
				auto notes = state ? state->notes() : nullptr;
				if (direct && !notes)
					notes = std::make_shared<RoutedMidiNotes>();
				state = std::make_shared<EventDelay>(delay != 0, std::move(notes));
			}
			const size_t input = static_cast<size_t>(
				std::lower_bound(target.eventInputs.begin(), target.eventInputs.end(), connection.from) -
				target.eventInputs.begin());
			target.eventDelays.resize(target.eventInputs.size());
			target.eventDelays[input] = {delay, state.get()};
			if (state->notes())
				target.routedMidiNotes.push_back(state->notes().get());
			m_eventDelayStates.emplace(key, std::move(state));
		}
	}

	void CompiledGraph::assignIdentities()
	{
		m_identities.resize(m_nodes.size());
		m_senders.resize(m_nodes.size());
		std::map<std::pair<NodeKind, ObjectId>, uint32_t> ordinals;
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			const Node& node = m_nodes[i];
			uint32_t ordinal = node.identity;
			if (ordinal == g_autoIdentity)
				ordinal = ordinals.try_emplace({node.kind, node.object}, 0).first->second++;
			m_identities[i] = {node.kind, node.object, ordinal};
			m_senders[i] = node.chainOf != 0 ? NodeIdentity{NodeKind::Channel, node.chainOf, 0} : m_identities[i];
		}
	}

	std::shared_ptr<const CompiledGraph::DelayState> CompiledGraph::findDelay(const DelayKey& key) const
	{
		// What plays into a channel or an output bus reaches its source node once it has plugin slots, so for the
		// receiving node both kinds are one: the first insert added and the last one removed keep the lines (#2911).
		// The input tells an object's two nodes apart, as none sends to both.
		const auto receiver = [](NodeIdentity identity)
		{
			if (identity.kind == NodeKind::ChannelSource)
				identity.kind = NodeKind::Channel;
			else if (identity.kind == NodeKind::BusSource)
				identity.kind = NodeKind::OutputBus;
			return identity;
		};
		const NodeIdentity target = receiver(key.target);
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			if (!(receiver(m_identities[i]) == target))
				continue;
			const Node& node = m_nodes[i];
			if (key.sideChain < 0)
			{
				for (size_t input = 0; input < node.audioInputs.size(); ++input)
					if (node.delays[input].state != nullptr &&
						m_senders[static_cast<size_t>(node.audioInputs[input])] == key.input)
						return node.delays[input].state;
				continue;
			}
			if (static_cast<size_t>(key.sideChain) >= node.sideChains.size())
				continue;
			for (const SideChainSource& source : node.sideChains[static_cast<size_t>(key.sideChain)].inputs)
				if (source.delay.state != nullptr && m_senders[static_cast<size_t>(source.from)] == key.input)
					return source.delay.state;
		}
		return nullptr;
	}

	void CompiledGraph::carryDelayLines() const noexcept
	{
		if (!m_carryPending)
			return;
		m_carryPending = false;
		size_t index = 0;
		const auto carry = [this, &index](const InputDelay& delay)
		{
			const size_t slot = index++;
			DelayState* state = delay.state.get();
			if (state == nullptr || !state->pending.load(std::memory_order_relaxed))
				return;
			state->pending.store(false, std::memory_order_release);
			primeDelay(*state);
			// The graph's own storage owns the resolved reference from here on, so the audio thread never frees it
			// and a chain of graphs that never played doesn't stay alive with the newest one.
			m_resolvedPrevious[slot] = std::move(state->previous);
		};
		for (const Node& node : m_nodes)
		{
			for (const InputDelay& delay : node.delays)
				carry(delay);
			for (const SideChainBus& bus : node.sideChains)
				for (const SideChainSource& source : bus.inputs)
					carry(source.delay);
		}
	}

	void CompiledGraph::primeDelay(DelayState& state) const noexcept
	{
		const DelayState* previous = state.previous.get();
		if (previous == nullptr)
			return;
		// A graph compiled between two others may never have played, so its state is still pending: the line is the
		// one of the graph before it that did play. Follow that chain to it.
		while (previous->pending.load(std::memory_order_acquire) && previous->previous != nullptr)
			previous = previous->previous.get();
		if (previous->pending.load(std::memory_order_acquire))
			return; // no graph with this line has played: the input was playing without a delay

		// The line that is playing: the last length samples that arrived, in a ring of size samples per channel, the
		// oldest at read. A line that fades out is one until its fade is over: then the ring gets no input anymore,
		// and what it holds is old. While a line that grew still holds the old delay, only that many samples count.
		const bool fadingOut = previous->frames == 0;
		const uint32_t size = fadingOut ? previous->originFrames : previous->frames;
		const std::shared_ptr<DelayStorage>& storage = fadingOut ? previous->origin : previous->storage;
		const int lineChannels = fadingOut ? previous->originChannels : previous->channels;
		if (storage == nullptr || size == 0 || lineChannels <= 0 || lineChannels != state.channels ||
			(fadingOut && previous->fadeLeft == 0))
			return;
		const size_t first = fadingOut ? previous->originFirstSample : previous->firstSample;
		const uint32_t position = fadingOut ? previous->carryRead : storage->positions[previous->positionSlot];
		const float* samples = storage->samples.data() + first;
		const auto channels = static_cast<size_t>(lineChannels);
		if (!fadingOut && state.frames == size)
		{
			// The compensation stayed the same: the line carries on where it was, including a crossfade or hold the
			// graph that played was still in.
			std::copy(samples, samples + (size_t{size} * channels),
				state.storage->samples.data() + static_cast<ptrdiff_t>(state.firstSample));
			state.storage->positions[state.positionSlot] = position;
			if (previous->hold > 0 || previous->fadeLeft > 0)
			{
				state.origin = previous->origin;
				state.originFirstSample = previous->originFirstSample;
				state.originFrames = previous->originFrames;
				state.originChannels = previous->originChannels;
				state.carryRead = previous->carryRead;
				state.shift = previous->shift;
				state.hold = previous->hold;
				state.fadeLeft = previous->fadeLeft;
				state.fadeTotal = previous->fadeTotal;
			}
			return;
		}
		const uint32_t unused = fadingOut || previous->hold > 0 ? previous->shift : 0;
		const uint32_t length = size - unused;
		const uint32_t read = fadingOut ? position : (position + unused) % size;
		const auto fadeOutOld = [&]
		{
			state.origin = storage;
			state.originFirstSample = first;
			state.originFrames = size;
			state.originChannels = lineChannels;
			state.carryRead = read;
			state.fadeTotal = fadingOut && state.frames == 0 ? previous->fadeTotal : std::min(m_maxFrames, length);
			state.fadeLeft = fadingOut && state.frames == 0 ? previous->fadeLeft : state.fadeTotal;
		};
		if (state.frames == 0)
		{
			// The compensation dropped to zero: fade the old line out into the undelayed input, over at most a block.
			// If the graph that played was fading it out too, that fade goes on where it was.
			fadeOutOld();
			state.shift = unused;
			return;
		}

		// The newest samples go where the new delay will read them last.
		const uint32_t kept = std::min(length, state.frames);
		const uint32_t growth = state.frames - kept;
		float* out = state.storage->samples.data() + state.firstSample;
		for (size_t c = 0; c < channels; ++c)
			for (uint32_t frame = 0; frame < kept; ++frame)
				out[(c * state.frames) + growth + frame] =
					samples[(c * size) + ((size_t{read} + (length - kept) + frame) % size)];
		state.storage->positions[state.positionSlot] = 0;
		if (length > state.frames)
		{
			// The delay shrank: every sample the new line needs is there, and the old line crossfades out into them
			// over at most a block.
			fadeOutOld();
		}
		else if (growth > 0)
		{
			// The delay grew: the older samples it would need are not there. The old delay plays on for the whole
			// growth, from the new line, then it crossfades into the new one.
			state.shift = growth;
			state.hold = growth;
			state.fadeTotal = std::min(m_maxFrames, state.frames);
			state.fadeLeft = state.fadeTotal;
		}
	}

	int CompiledGraph::find(ObjectId object) const
	{
		if (object == 0)
			return -1;
		const auto node = std::find_if(m_nodes.begin(), m_nodes.end(),
			[object](const Node& n)
			{
				return n.object == object &&
					(n.kind == NodeKind::InputBus || n.kind == NodeKind::OutputBus || n.kind == NodeKind::Channel ||
						n.kind == NodeKind::PluginSlot);
			});
		return node != m_nodes.end() ? static_cast<int>(node - m_nodes.begin()) : -1;
	}

	float* const* CompiledGraph::audio(int node) const
	{
		return m_channels.data() + m_nodes[static_cast<size_t>(node)].firstSent;
	}

	EventBuffer& CompiledGraph::events(int node) const
	{
		return m_eventsIn[static_cast<size_t>(node)];
	}

	void CompiledGraph::process(
		uint32_t frames, const TransportBlock& transport, rt::WorkerPool* workers) const noexcept
	{
		GNUBASE_ASSERT(frames <= m_maxFrames);
		frames = std::min(frames, m_maxFrames);
		// A graph that replaces another primes its taken-over delay lines before any node reads them.
		carryDelayLines();
		// The same mode on every thread, whichever processes a node: subnormal numbers become zero.
		const rt::ScopedDenormalsDisabled denormals;
		pullLinks(frames);
		const size_t usable = m_width > 1 ? m_width - 1 : 0; // workers besides this thread
		const size_t helpers = workers != nullptr ? std::min(workers->workers(), usable) : 0;
		if (helpers > 0)
		{
			m_scheduler->run(frames, transport, *workers, helpers);
			return;
		}
		const auto start = std::chrono::steady_clock::now();
		for (const int index : m_liveOrder)
			processNode(static_cast<size_t>(index), frames, transport);
		m_scheduler->processedAlone(static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
	}

	int64_t CompiledGraph::prefetchLead() const noexcept
	{
		return static_cast<int64_t>(
			m_prefetchHead.load(std::memory_order_acquire) - m_prefetchTail.load(std::memory_order_acquire));
	}

	bool CompiledGraph::prefetch(const TransportBlock& transport) const noexcept
	{
		if (!prefetching())
			return false;
		const uint64_t head = m_prefetchHead.load(std::memory_order_relaxed);
		const uint64_t tail = m_prefetchTail.load(std::memory_order_acquire);
		const uint32_t frames = m_prefetchBlock;
		const uint32_t capacity = frames * (m_prefetchBlocks + 1);
		if (head + frames > tail + capacity)
			return false;
		carryDelayLines();
		const rt::ScopedDenormalsDisabled denormals;
		for (const int index : m_prefetchedNodes)
			processNode(static_cast<size_t>(index), frames, transport);
		for (const std::unique_ptr<PrefetchLink>& link : m_links)
		{
			for (int c = 0; c < link->channels; ++c)
			{
				const float* in =
					m_channels[m_nodes[static_cast<size_t>(link->node)].firstChannel + static_cast<size_t>(c)];
				float* ring = link->samples.data() + (static_cast<size_t>(c) * capacity);
				for (uint32_t i = 0; i < frames; ++i)
					ring[(head + i) % capacity] = in[i];
			}
			if (link->events.empty())
				continue;
			uint64_t written = link->eventsHead.load(std::memory_order_relaxed);
			const uint64_t read = link->eventsTail.load(std::memory_order_acquire);
			uint64_t lost = 0;
			for (const ProcessEvent& event : m_eventsOut[static_cast<size_t>(link->node)])
			{
				if (written - read >= link->events.size())
				{
					++lost;
					continue;
				}
				LinkEvent& slot = link->events[written % link->events.size()];
				slot.frame = head + event.offset;
				slot.event = event;
				if (event.type == ProcessEvent::Type::SysEx)
				{
					// The message's bytes belong to the block that made it, so the link carries a copy.
					slot.event.size = event.data != nullptr ? event.size : 0;
					slot.event.data = link->sysex->write(event.data, slot.event.size);
					if (slot.event.data == nullptr)
					{
						++lost;
						continue;
					}
				}
				slot.sysexEnd = link->sysex->written();
				++written;
			}
			link->eventsHead.store(written, std::memory_order_release);
			if (lost > 0)
				m_prefetchLostEvents.fetch_add(lost, std::memory_order_relaxed);
		}
		m_prefetchHead.store(head + frames, std::memory_order_release);
		return true;
	}

	void CompiledGraph::flushPrefetch() const noexcept
	{
		m_prefetchTail.store(m_prefetchHead.load(std::memory_order_relaxed), std::memory_order_release);
		for (const std::unique_ptr<PrefetchLink>& link : m_links)
		{
			if (link->events.empty())
				continue;
			// The last block is over, so its messages' bytes go too, and the caller has the whole ring to fill.
			const uint64_t written = link->eventsHead.load(std::memory_order_acquire);
			if (written != link->eventsTail.load(std::memory_order_relaxed))
				link->sysexPlayed = link->events[(written - 1) % link->events.size()].sysexEnd;
			link->sysex->release(link->sysexPlayed);
			link->eventsTail.store(written, std::memory_order_release);
		}
	}

	void CompiledGraph::pullLinks(uint32_t frames) const noexcept
	{
		if (m_links.empty())
			return;
		const uint64_t tail = m_prefetchTail.load(std::memory_order_relaxed);
		const uint64_t head = m_prefetchHead.load(std::memory_order_acquire);
		const bool queued = head >= tail + frames;
		if (!queued)
			m_prefetchDropouts.fetch_add(1, std::memory_order_relaxed);
		for (const std::unique_ptr<PrefetchLink>& link : m_links)
		{
			float* const* audio = m_channels.data() + m_nodes[static_cast<size_t>(link->node)].firstChannel;
			for (int c = 0; c < link->channels; ++c)
			{
				if (!queued)
				{
					std::memset(audio[c], 0, frames * sizeof(float));
					continue;
				}
				const float* ring = link->samples.data() + (static_cast<size_t>(c) * link->capacity);
				for (uint32_t i = 0; i < frames; ++i)
					audio[c][i] = ring[(tail + i) % link->capacity];
			}
			if (link->events.empty())
				continue;
			EventBuffer& out = m_eventsOut[static_cast<size_t>(link->node)];
			out.clear();
			link->sysex->release(link->sysexPlayed); // the last block's, which nothing points at any more
			uint64_t read = link->eventsTail.load(std::memory_order_relaxed);
			const uint64_t written = link->eventsHead.load(std::memory_order_acquire);
			for (; read < written; ++read)
			{
				LinkEvent& slot = link->events[read % link->events.size()];
				if (slot.frame >= tail + frames)
					break;
				link->sysexPlayed = slot.sysexEnd;
				// An event that came after its frame played (a dropout) plays at the start of the next block.
				slot.event.offset = slot.frame > tail ? static_cast<uint32_t>(slot.frame - tail) : 0;
				// A full buffer drops note-ons first, so a note-off still arrives and the note doesn't hang.
				if (endsNotes(slot.event))
					out.addEnd(slot.event);
				else
					out.add(slot.event);
			}
			link->eventsTail.store(read, std::memory_order_release);
		}
		m_prefetchTail.store(tail + frames, std::memory_order_release);
	}

	uint64_t CompiledGraph::busyNanoseconds(size_t thread) const
	{
		return m_scheduler->busy(thread);
	}

	void CompiledGraph::processNode(size_t i, uint32_t frames, const TransportBlock& transport) const noexcept
	{
		const Node& node = m_nodes[i];
		if (node.chain < 0)
		{
			runNode(i, frames, transport);
			return;
		}
		Chain& chain = m_chains[static_cast<size_t>(node.chain)];
		if (static_cast<int>(i) == chain.desc.nodes.front())
			beginChain(chain, frames, transport);
		if (node.ring != nullptr)
		{
			PrefetchRing& ring = *node.ring;
			float* const* out = m_channels.data() + node.firstSent;
			if (chain.silent)
			{
				for (int c = 0; c < ring.channels; ++c)
					std::memset(out[c], 0, frames * sizeof(float));
			}
			else if (chain.frames == 0)
			{
				for (int c = 0; c < ring.channels; ++c)
				{
					const float* in = ring.samples.data() + (static_cast<size_t>(c) * ring.capacity);
					const auto from = static_cast<uint32_t>(chain.next % ring.capacity);
					const uint32_t first = std::min(frames, ring.capacity - from);
					std::memcpy(out[c], in + from, first * sizeof(float));
					std::memcpy(out[c] + first, in, (frames - first) * sizeof(float));
				}
			}
			else if (chain.ahead > 0)
			{
				for (int c = 0; c < ring.channels; ++c)
				{
					const float* in = ring.samples.data() + (static_cast<size_t>(c) * ring.capacity);
					for (uint32_t f = 0; f < chain.ahead; ++f)
						out[c][f] = in[(chain.next + f) % ring.capacity];
				}
			}
		}
		if (chain.frames > 0)
			runNode(i, chain.frames, chain.transport);
		if (node.ring != nullptr && !chain.silent && chain.frames > 0)
		{
			PrefetchRing& ring = *node.ring;
			float* const* out = m_channels.data() + node.firstSent;
			const float* const* in = m_channels.data() + node.firstChannel;
			if (chain.restarts)
			{
				for (int c = 0; c < ring.channels; ++c)
				{
					std::memcpy(out[c], in[c], chain.frames * sizeof(float));
					const float* old = ring.samples.data() + (static_cast<size_t>(c) * ring.capacity);
					for (uint32_t f = 0; f < chain.fade; ++f)
					{
						const float previous = old[(chain.next + f) % ring.capacity];
						out[c][f] = previous +
							((in[c][f] - previous) * (static_cast<float>(f + 1) / static_cast<float>(chain.fade + 1)));
					}
				}
			}
			else
			{
				for (int c = 0; c < ring.channels; ++c)
					std::memcpy(out[c] + chain.ahead, in[c], chain.frames * sizeof(float));
			}
		}
		if (static_cast<int>(i) == chain.desc.nodes.back())
			endChain(chain, frames);
	}

	void CompiledGraph::beginChain(Chain& chain, uint32_t frames, const TransportBlock& transport) const noexcept
	{
		PrefetchChain& link = *chain.desc.chain;
		const uint64_t next = m_stream->next();
		const uint64_t epoch = m_stream->epoch();
		chain.next = next;
		chain.head = 0;
		chain.ahead = 0;
		chain.fade = 0;
		chain.frames = 0;
		chain.claimed = false;
		chain.restarts = false;
		chain.silent = false;
		const auto publishMeters = [&]
		{
			if (chain.desc.meters != nullptr)
				chain.desc.meters->publishMeters(next + frames);
		};
		const auto ready = [&]
		{
			return link.epoch.load(std::memory_order_acquire) == epoch &&
				link.head.load(std::memory_order_acquire) >= next + frames;
		};
		if (ready())
		{
			chain.resetOnRestart = false;
			publishMeters();
			return;
		}
		// A prefetch thread may be processing these very frames: it is done sooner than this block's side would be if
		// it had only started now, as the blocks are the same.
		const auto start = std::chrono::steady_clock::now();
		while (link.claimed.exchange(true, std::memory_order_acq_rel))
		{
			if (ready())
			{
				chain.resetOnRestart = false;
				publishMeters();
				return;
			}
			if (m_stream->waitedTooLong(start, frames / m_sampleRate))
			{
				chain.silent = true;
				m_stream->dropped();
				return;
			}
			rt::cpuPause();
		}
		chain.claimed = true;
		const uint64_t head = link.head.load(std::memory_order_relaxed);
		chain.head = head;
		if (link.epoch.load(std::memory_order_relaxed) != epoch || head < next)
		{
			chain.restarts = true;
			chain.frames = frames;
			chain.transport = transport;
			// What ran ahead measured for frames of another timeline, which won't play.
			if (chain.desc.meters != nullptr)
				chain.desc.meters->restartMeters();
			const uint64_t ahead = head > next ? head - next : 0;
			const auto longest = static_cast<uint64_t>(m_sampleRate * g_restartFade);
			chain.fade = static_cast<uint32_t>(std::min({ahead, uint64_t{frames}, longest}));
			if (std::exchange(chain.resetOnRestart, false))
				for (const int node : chain.desc.nodes)
					if (Processor* const processor = m_nodes[static_cast<size_t>(node)].processor)
						processor->resetMidi();
			return;
		}
		chain.resetOnRestart = false;
		if (head >= next + frames)
		{
			publishMeters();
			return; // it was done meanwhile
		}
		const auto ahead = static_cast<uint32_t>(head - next);
		chain.ahead = ahead;
		chain.frames = frames - ahead;
		chain.transport = ahead > 0 ? m_stream->partOf(transport, ahead, chain.segments) : transport;
		publishMeters();
	}

	void CompiledGraph::endChain(Chain& chain, uint32_t frames) const noexcept
	{
		PrefetchChain& link = *chain.desc.chain;
		EventBuffer* const played = chain.desc.played.get();
		if (played != nullptr)
			played->clear();
		EventBuffer* const instrumentPlayed = chain.desc.instrumentPlayed.get();
		if (instrumentPlayed != nullptr)
			instrumentPlayed->clear();
		if (EventBuffer* const direct = chain.desc.direct.get(); direct != nullptr)
		{
			if (chain.frames == 0)
				direct->clear(); // the last block's
			else
				direct->delay(frames - chain.frames);
		}
		if (chain.silent)
			return;
		if (chain.restarts)
		{
			// Playback stopped or went elsewhere: what ran ahead fades out into what plays now.
			if (played != nullptr && chain.desc.made != nullptr)
				for (const ProcessEvent& event : *chain.desc.made)
					played->add(event);
			if (instrumentPlayed != nullptr && chain.desc.instrumentMade != nullptr)
				for (const ProcessEvent& event : *chain.desc.instrumentMade)
					instrumentPlayed->add(event);
			link.eventsTail.store(link.eventsHead.load(std::memory_order_relaxed), std::memory_order_release);
			link.position.store(positionAfter(chain.transport), std::memory_order_release);
			link.head.store(chain.next + frames, std::memory_order_release);
			link.epoch.store(m_stream->epoch(), std::memory_order_release);
			link.claimed.store(false, std::memory_order_release);
			return;
		}
		if (chain.frames > 0)
		{
			// after a stop or a locate, a thread may still be reading the rings along the old timeline: the new
			// frames are thrown away with it, and no thread starts work until the new timeline is there
			if (m_stream->timelineEpoch() == m_stream->epoch())
			{
				for (const ChainOutput& output : chain.outputs)
				{
					const Node& node = m_nodes[static_cast<size_t>(output.node)];
					PrefetchRing& ring = *output.ring;
					const auto from = static_cast<uint32_t>(chain.head % ring.capacity);
					const uint32_t first = std::min(chain.frames, ring.capacity - from);
					for (int c = 0; c < ring.channels; ++c)
					{
						const float* in = m_channels[node.firstChannel + static_cast<size_t>(c)];
						float* out = ring.samples.data() + (static_cast<size_t>(c) * ring.capacity);
						std::memcpy(out + from, in, first * sizeof(float));
						std::memcpy(out, in + first, (chain.frames - first) * sizeof(float));
					}
				}
			}
			pushEvents(chain, chain.head);
			link.position.store(positionAfter(chain.transport), std::memory_order_release);
			link.head.store(chain.head + chain.frames, std::memory_order_release);
		}
		if (chain.claimed)
			link.claimed.store(false, std::memory_order_release);
		const uint64_t next = chain.next;
		uint64_t read = link.eventsTail.load(std::memory_order_relaxed);
		const uint64_t written = link.eventsHead.load(std::memory_order_acquire);
		for (; read < written; ++read)
		{
			const PrefetchChain::Event& made = link.events[read % link.events.size()];
			if (made.frame >= next + frames)
				break;
			ProcessEvent event = made.event;
			event.offset = made.frame > next ? static_cast<uint32_t>(made.frame - next) : 0;
			if (made.instrument)
			{
				if (instrumentPlayed != nullptr)
					instrumentPlayed->add(event);
			}
			else if (played != nullptr)
			{
				played->add(event);
			}
		}
		link.eventsTail.store(read, std::memory_order_release);
	}

	void CompiledGraph::pushEvents(const Chain& chain, uint64_t head) noexcept
	{
		PrefetchChain& link = *chain.desc.chain;
		// The ring has room for a block's events: prefetchChain waits for it, and a block that plays now has taken
		// out what came before.
		const auto addEvents = [&link, head](const EventBuffer* const made, bool instrument)
		{
			if (made == nullptr)
				return;
			uint64_t written = link.eventsHead.load(std::memory_order_relaxed);
			const uint64_t read = link.eventsTail.load(std::memory_order_acquire);
			for (const ProcessEvent& event : *made)
				if (written - read < link.events.size())
					link.events[written++ % link.events.size()] = {head + event.offset, event, instrument};
			link.eventsHead.store(written, std::memory_order_release);
		};
		addEvents(chain.desc.made.get(), false);
		addEvents(chain.desc.instrumentMade.get(), true);
	}

	uint64_t CompiledGraph::prefetchHead() const noexcept
	{
		uint64_t head = 0;
		for (const Chain& chain : m_chains)
			if (chain.desc.chain->epoch.load(std::memory_order_acquire) == m_stream->epoch())
				head = std::max(head, chain.desc.chain->head.load(std::memory_order_acquire));
		return head;
	}

	bool CompiledGraph::prefetchChain() const noexcept
	{
		const uint32_t frames = m_maxFrames;
		const auto waits = [&](const Chain& chain)
		{
			const PrefetchChain& link = *chain.desc.chain;
			const uint64_t next = m_stream->next();
			const uint64_t head = link.head.load(std::memory_order_acquire);
			const uint64_t epoch = m_stream->epoch();
			if (!chain.desc.ahead || link.epoch.load(std::memory_order_acquire) != epoch ||
				m_stream->timelineEpoch() != epoch || head < next ||
				head + frames > std::min(next + std::min(m_stream->lead(), chain.ringCapacity), m_stream->limit()) ||
				link.eventsHead.load(std::memory_order_acquire) - link.eventsTail.load(std::memory_order_acquire) +
						g_maxEventsPerBlock >
					link.events.size())
				return false;
			for (const int upstream : chain.upstream)
			{
				const Chain& upper = m_chains[static_cast<size_t>(upstream)];
				const PrefetchChain& upperLink = *upper.desc.chain;
				if (!upper.desc.ahead || upperLink.epoch.load(std::memory_order_acquire) != epoch ||
					upperLink.head.load(std::memory_order_acquire) < head + frames)
					return false;
			}
			const Processor* const source = m_nodes[static_cast<size_t>(chain.desc.nodes.front())].processor;
			TransportSegment segment;
			return source == nullptr || source->readyAhead(m_stream->transportAt(head, frames, segment));
		};
		// Another thread may take the chain chosen first, but each time it does, that one has work.
		for (size_t attempt = 0; attempt < m_chains.size(); ++attempt)
		{
			const Chain* furthest = nullptr;
			uint64_t behind = 0;
			for (const Chain& chain : m_chains)
			{
				const uint64_t head = chain.desc.chain->head.load(std::memory_order_acquire);
				if ((furthest == nullptr || head < behind) &&
					!chain.desc.chain->claimed.load(std::memory_order_relaxed) && waits(chain))
				{
					furthest = &chain;
					behind = head;
				}
			}
			if (furthest == nullptr)
				return false;
			PrefetchChain& link = *furthest->desc.chain;
			if (link.claimed.exchange(true, std::memory_order_acq_rel))
				continue;
			const bool still = waits(*furthest); // the device's block may have taken it meanwhile
			if (still)
			{
				const uint64_t head = link.head.load(std::memory_order_relaxed);
				MeterSink* const sink = furthest->desc.meters.get();
				MeterPublication* meters = nullptr;
				uint64_t meterSlot = 0;
				if (sink != nullptr)
					meters = sink->beginMeters(head, meterSlot);
				TransportSegment segment;
				const TransportBlock transport = m_stream->transportAt(head, frames, segment);
				for (const int node : furthest->desc.nodes)
					runNode(static_cast<size_t>(node), frames, transport, true, head, meters);
				for (const ChainOutput& output : furthest->outputs)
				{
					const Node& node = m_nodes[static_cast<size_t>(output.node)];
					PrefetchRing& ring = *output.ring;
					const auto from = static_cast<uint32_t>(head % ring.capacity);
					const uint32_t first = std::min(frames, ring.capacity - from);
					for (int c = 0; c < ring.channels; ++c)
					{
						const float* in = m_channels[node.firstChannel + static_cast<size_t>(c)];
						float* out = ring.samples.data() + (static_cast<size_t>(c) * ring.capacity);
						std::memcpy(out + from, in, first * sizeof(float));
						std::memcpy(out, in + first, (frames - first) * sizeof(float));
					}
				}
				pushEvents(*furthest, head);
				link.position.store(positionAfter(transport), std::memory_order_release);
				if (sink != nullptr)
					sink->endMeters(meterSlot);
				link.head.store(head + frames, std::memory_order_release);
			}
			link.claimed.store(false, std::memory_order_release);
			if (still)
				return true;
		}
		return false;
	}

	void CompiledGraph::runNode(size_t i, uint32_t frames, const TransportBlock& transport, bool ahead, uint64_t frame,
		MeterPublication* meters) const noexcept
	{
		const Node& node = m_nodes[i];
		float* const* audio = m_channels.data() + node.firstChannel;
		if (!node.deviceInput && (node.kind != NodeKind::InputBus || !node.audioInputs.empty()))
			for (int c = 0; c < std::max(node.channels, node.outputChannels); ++c)
				std::memset(audio[c], 0, frames * sizeof(float));
		const int chainIndex = node.chain;
		const uint32_t chainOffset = !ahead && chainIndex >= 0 ? m_chains[static_cast<size_t>(chainIndex)].ahead : 0;
		for (size_t input = 0; input < node.audioInputs.size(); ++input)
		{
			const int fromIndex = node.audioInputs[input];
			const Node& from = m_nodes[static_cast<size_t>(fromIndex)];
			const bool sameChain = chainIndex >= 0 && from.chain == chainIndex;
			if (ahead && !sameChain)
			{
				if (node.audioInputsLive[input] != 0)
					continue; // live input that isn't heard, as an unmonitored input bus
				const PrefetchRing* ring = from.ring;
				GNUBASE_ASSERT(ring != nullptr);
				const int senderChannels = from.outputChannels;
				GNUBASE_ASSERT(senderChannels <= static_cast<int>(g_maxFormatSpeakers));
				std::array<const float*, g_maxFormatSpeakers> source{};
				float* const scratch = m_chains[static_cast<size_t>(chainIndex)].scratch.data();
				for (int c = 0; c < senderChannels && c < static_cast<int>(g_maxFormatSpeakers); ++c)
				{
					const float* in = ring->samples.data() + (static_cast<size_t>(c) * ring->capacity);
					float* out = scratch + (static_cast<size_t>(c) * m_maxFrames);
					for (uint32_t f = 0; f < frames; ++f)
						out[f] = in[(frame + f) % ring->capacity];
					source[static_cast<size_t>(c)] = out;
				}
				mixInto(source.data(), senderChannels, node.taps[input], node.delays[input], audio, frames, 0);
				continue;
			}
			const float* const* source = m_channels.data() + (sameChain ? from.firstChannel : from.firstSent);
			mixInto(source, from.outputChannels, node.taps[input], node.delays[input], audio, frames,
				sameChain ? 0 : chainOffset);
		}
		// The side-chain buses are the node's other inputs, each summed in its sources' node order.
		if (!ahead)
			for (const SideChainBus& bus : node.sideChains)
			{
				float* const* samples = m_channels.data() + bus.firstChannel;
				for (int c = 0; c < bus.channels; ++c)
					std::memset(samples[c], 0, frames * sizeof(float));
				for (const SideChainSource& source : bus.inputs)
				{
					const Node& from = m_nodes[static_cast<size_t>(source.from)];
					const bool sameChain = chainIndex >= 0 && from.chain == chainIndex;
					const float* const* samplesIn =
						m_channels.data() + (sameChain ? from.firstChannel : from.firstSent);
					mixInto(samplesIn, from.outputChannels, source.taps, source.delay, samples, frames,
						sameChain ? 0 : chainOffset);
				}
			}

		EventBuffer& eventsIn = m_eventsIn[i];
		for (size_t input = 0; input < node.eventInputs.size(); ++input)
		{
			const EventBuffer& events = m_eventsOut[static_cast<size_t>(node.eventInputs[input])];
			if (!node.eventDelays.empty() && node.eventDelays[input].state != nullptr)
				node.eventDelays[input].state->addTo(events, eventsIn, frames, node.eventDelays[input].frames);
			else
				eventsIn.merge(events);
		}

		EventBuffer& eventsOut = m_eventsOut[i];
		eventsOut.clear();
		if (node.processor != nullptr)
			node.processor->process({audio, node.channels, frames, eventsIn, eventsOut, transport,
				node.sideChains.empty() ? nullptr : m_sideChainBuses.data() + node.firstSideChain,
				static_cast<int>(node.sideChains.size()),
				node.routedMidiNotes.empty() ? nullptr : &node.routedMidiNotes, meters});
		else
			for (const ProcessEvent& event : eventsIn)
				eventsOut.add(event);
		eventsIn.clear();
	}

	void CompiledGraph::mixInto(const float* const* source, int sourceChannels, const std::vector<Tap>& taps,
		const InputDelay& delay, float* const* target, uint32_t frames, uint32_t sourceOffset) noexcept
	{
		DelayState* state = delay.state.get();
		if (state != nullptr && state->frames == 0 && state->origin != nullptr && state->originFrames > 0 &&
			state->fadeLeft > 0 && state->fadeTotal > 0)
		{
			// The compensation dropped to zero: the old line fades out into the input as it is, over at most a
			// block, so the path doesn't jump forward with a click. The line still takes the input meanwhile, so
			// that a graph that needs it again before the fade is over finds it complete.
			float* oldSamples = state->origin->samples.data() + state->originFirstSample;
			const size_t length = state->originFrames;
			uint32_t read = state->carryRead;
			size_t write = (read + length - state->shift) % length;
			for (uint32_t i = 0; i < frames; ++i)
			{
				for (const Tap& tap : taps)
				{
					float sample = source[tap.from][sourceOffset + i];
					if (state->fadeLeft > 0)
					{
						const float ramp = static_cast<float>(state->fadeTotal - state->fadeLeft + 1) /
							static_cast<float>(state->fadeTotal);
						const float delayed = oldSamples[(static_cast<size_t>(tap.from) * length) + read];
						sample = delayed + ((sample - delayed) * ramp);
					}
					if (tap.gain != 1.0f)
						sample *= tap.gain;
					target[tap.to][i] += sample;
				}
				if (state->fadeLeft > 0)
				{
					for (int c = 0; c < sourceChannels; ++c)
						oldSamples[(static_cast<size_t>(c) * length) + write] = source[c][sourceOffset + i];
					write = write + 1 == length ? 0 : write + 1;
					read = read + 1 == length ? 0 : read + 1;
					--state->fadeLeft;
				}
			}
			state->carryRead = read;
			return;
		}
		if (state != nullptr && state->frames != 0 && state->storage != nullptr)
		{
			// Read the delay first, channel by channel for each frame, then write this block's samples into the
			// ring: a delay shorter than the block overwrites slots the same block reads. While a taken-over line
			// changes length, the old delay is read alongside and crossfaded out.
			DelayStorage& storage = *state->storage;
			float* ring = storage.samples.data() + state->firstSample;
			uint32_t& ringPosition = storage.positions[state->positionSlot];
			const size_t length = state->frames;
			uint32_t position = ringPosition;
			uint32_t carryRead = state->carryRead;
			const bool hasOrigin = state->origin != nullptr && state->originFrames > 0;
			const float* origin = hasOrigin ? state->origin->samples.data() + state->originFirstSample : nullptr;
			const uint32_t originFrames = state->originFrames;
			for (uint32_t i = 0; i < frames; ++i)
			{
				const bool carrying = state->hold > 0 || state->fadeLeft > 0;
				const float* shrinking = carrying && state->shift == 0 ? origin : nullptr;
				for (const Tap& tap : taps)
				{
					float sample = ring[(static_cast<size_t>(tap.from) * length) + position];
					if (carrying)
					{
						const float old = shrinking != nullptr
							? shrinking[(static_cast<size_t>(tap.from) * originFrames) + carryRead]
							: ring[(static_cast<size_t>(tap.from) * length) +
								  ((static_cast<size_t>(position) + state->shift) % length)];
						if (state->hold > 0)
						{
							sample = old;
						}
						else
						{
							const float ramp = static_cast<float>(state->fadeTotal - state->fadeLeft + 1) /
								static_cast<float>(state->fadeTotal);
							sample = old + ((sample - old) * ramp);
						}
					}
					if (tap.gain != 1.0f)
						sample *= tap.gain;
					target[tap.to][i] += sample;
				}
				for (int c = 0; c < sourceChannels; ++c)
					ring[(static_cast<size_t>(c) * length) + position] = source[c][sourceOffset + i];
				position = position + 1 == length ? 0 : position + 1;
				if (carrying)
				{
					if (state->hold > 0)
						--state->hold;
					else if (state->fadeLeft > 0)
						--state->fadeLeft;
					if (shrinking != nullptr)
					{
						++carryRead;
						if (carryRead == originFrames)
							carryRead = 0;
					}
				}
			}
			ringPosition = position;
			state->carryRead = carryRead;
			return;
		}
		for (const Tap& tap : taps)
		{
			const float* in = source[tap.from] + sourceOffset;
			float* out = target[tap.to];
			if (tap.gain == 1.0f)
				for (uint32_t i = 0; i < frames; ++i)
					out[i] += in[i];
			else
				for (uint32_t i = 0; i < frames; ++i)
					out[i] += in[i] * tap.gain;
		}
	}
}
